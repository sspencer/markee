#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _DEFAULT_SOURCE
#endif

#include "mdns.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <dns_sd.h>
#endif

#define MDNS_GROUP_ADDR      "224.0.0.251"
#define MDNS_PORT            5353
#define MDNS_DEFAULT_TTL     120U
#define MDNS_SERVICES_META   "_services._dns-sd._udp.local."
#define MDNS_MAX_IPV4        8
#define MDNS_MAX_IFADDRS     64

#define DNS_TYPE_A           1U
#define DNS_TYPE_PTR         12U
#define DNS_TYPE_TXT         16U
#define DNS_TYPE_SRV         33U
#define DNS_TYPE_ANY         255U

#define DNS_CLASS_IN         1U
#define DNS_CLASS_FLUSH      0x8000U
#define DNS_CLASS_QU         0x8000U

struct MarkeeMdnsAdvertiser {
    int sock_fd;
    pthread_t thread;
    bool thread_started;
    atomic_bool stop_flag;
#if defined(__APPLE__)
    DNSServiceRef sd_ref;
    bool using_dnssd;
#endif

    char instance_name[64];
    char host_local[128];
    char bind_host[64];
    uint16_t port;
    int width;
    int height;
    bool auth_required;
};

static uint16_t read_u16_be(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t read_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

static void write_u16_be(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFFU);
    p[1] = (uint8_t)(v & 0xFFU);
}

static void write_u32_be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFU);
    p[1] = (uint8_t)((v >> 16) & 0xFFU);
    p[2] = (uint8_t)((v >> 8) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
}

static double monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

/* Compare two DNS names case-insensitively, ignoring any trailing '.'. */
static bool dns_name_equal(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t la = strlen(a);
    size_t lb = strlen(b);
    while (la > 0 && a[la - 1] == '.') la--;
    while (lb > 0 && b[lb - 1] == '.') lb--;
    if (la != lb) return false;
    for (size_t i = 0; i < la; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    }
    return true;
}

/* Encode a dotted DNS name (e.g. "_markee._tcp.local.") into wire format.
 * Note: instance names containing dots are encoded as a single label via
 * encode_instance_fqdn(); this helper splits on '.'. */
static bool encode_dotted_name(uint8_t *buf, size_t cap, size_t *pos, const char *name) {
    if (!buf || !pos || !name) return false;
    size_t p = *pos;
    const char *s = name;
    while (*s) {
        if (*s == '.') {
            s++;
            continue;
        }
        const char *dot = strchr(s, '.');
        size_t llen = dot ? (size_t)(dot - s) : strlen(s);
        if (llen == 0 || llen > 63 || p + 1 + llen >= cap) return false;
        buf[p++] = (uint8_t)llen;
        memcpy(buf + p, s, llen);
        p += llen;
        s = dot ? dot + 1 : s + llen;
    }
    if (p >= cap) return false;
    buf[p++] = 0;
    *pos = p;
    return true;
}

/* Encode "<instance>._markee._tcp.local." where instance is a single DNS-SD label
 * (allowing spaces/dots safely inside the instance label). */
static bool encode_instance_fqdn(uint8_t *buf, size_t cap, size_t *pos, const char *instance) {
    if (!buf || !pos || !instance || !*instance) return false;
    size_t ilen = strlen(instance);
    if (ilen > 63) ilen = 63;
    if (*pos + 1 + ilen >= cap) return false;
    buf[(*pos)++] = (uint8_t)ilen;
    memcpy(buf + *pos, instance, ilen);
    *pos += ilen;
    return encode_dotted_name(buf, cap, pos, MARKEE_MDNS_SERVICE_TYPE);
}

/* Decode a DNS name (with RFC 1035 compression pointers and cycle protection).
 * Writes decoded labels joined by '.' into out (without trailing '.').
 * Advances *pos to the byte immediately after the name in the wire buffer. */
static bool decode_dns_name(const uint8_t *pkt, size_t len, size_t *pos,
                            char *out, size_t out_cap) {
    if (!pkt || !pos || !out || out_cap == 0 || *pos >= len) return false;
    size_t cur = *pos;
    size_t end_pos = 0;
    bool jumped = false;
    int jumps = 0;
    size_t o = 0;

    while (cur < len) {
        uint8_t tag = pkt[cur];
        if (tag == 0) {
            if (!jumped) end_pos = cur + 1;
            out[o] = '\0';
            *pos = end_pos;
            return true;
        }
        if ((tag & 0xC0U) == 0xC0U) {
            if (cur + 1 >= len) return false;
            size_t target = (size_t)(((uint16_t)(tag & 0x3FU) << 8) | (uint16_t)pkt[cur + 1]);
            if (target >= len) return false;
            if (!jumped) {
                end_pos = cur + 2;
                jumped = true;
            }
            if (++jumps > 16) return false;
            cur = target;
            continue;
        }
        if ((tag & 0xC0U) != 0) return false; /* invalid/reserved label type */
        size_t llen = (size_t)tag;
        cur++;
        if (cur + llen > len) return false;
        if (o > 0) {
            if (o + 1 >= out_cap) return false;
            out[o++] = '.';
        }
        if (o + llen >= out_cap) return false;
        memcpy(out + o, pkt + cur, llen);
        o += llen;
        cur += llen;
    }
    return false;
}

/* Decode only the first DNS label (for extracting instance name from "<inst>._markee._tcp.local."). */
static bool decode_first_label_and_suffix(const uint8_t *pkt, size_t len, size_t offset,
                                          char *first_out, size_t first_cap,
                                          char *suffix_out, size_t suffix_cap) {
    if (!pkt || offset >= len || !first_out || first_cap == 0 || !suffix_out || suffix_cap == 0) {
        return false;
    }
    size_t cur = offset;
    int jumps = 0;
    while (cur < len && (pkt[cur] & 0xC0U) == 0xC0U) {
        if (cur + 1 >= len || ++jumps > 16) return false;
        cur = (size_t)(((uint16_t)(pkt[cur] & 0x3FU) << 8) | (uint16_t)pkt[cur + 1]);
    }
    if (cur >= len) return false;
    uint8_t llen = pkt[cur];
    if (llen == 0 || (llen & 0xC0U) != 0 || cur + 1 + llen > len) return false;
    size_t copy = llen < first_cap - 1 ? llen : first_cap - 1;
    memcpy(first_out, pkt + cur + 1, copy);
    first_out[copy] = '\0';

    size_t rest = cur + 1 + llen;
    return decode_dns_name(pkt, len, &rest, suffix_out, suffix_cap);
}

static bool append_rr_header(uint8_t *buf, size_t cap, size_t *pos,
                             uint16_t rtype, uint16_t rclass, uint32_t ttl,
                             size_t *rdlen_offset) {
    if (*pos + 10 > cap) return false;
    write_u16_be(buf + *pos, rtype);
    write_u16_be(buf + *pos + 2, rclass);
    write_u32_be(buf + *pos + 4, ttl);
    *rdlen_offset = *pos + 8;
    write_u16_be(buf + *pos + 8, 0);
    *pos += 10;
    return true;
}

static void sanitize_label(const char *src, char *dst, size_t dst_cap, bool hostname_mode) {
    if (!dst || dst_cap == 0) return;
    size_t o = 0;
    if (src) {
        for (const unsigned char *p = (const unsigned char *)src; *p && o + 1 < dst_cap && o < 63; p++) {
            if (hostname_mode) {
                if (isalnum(*p) || *p == '-') {
                    dst[o++] = (char)tolower(*p);
                } else if (*p == '_' || *p == ' ') {
                    dst[o++] = '-';
                }
            } else {
                if (*p >= 0x20 && *p <= 0x7E) {
                    dst[o++] = (char)*p;
                }
            }
        }
    }
    while (o > 0 && (dst[o - 1] == ' ' || (hostname_mode && dst[o - 1] == '-'))) o--;
    dst[o] = '\0';
}

static void detect_local_hostname(char *out_short, size_t short_cap,
                                  char *out_fqdn, size_t fqdn_cap) {
    char raw[128] = {0};
    if (gethostname(raw, sizeof(raw) - 1) != 0 || !raw[0]) {
        snprintf(raw, sizeof(raw), "markee");
    }
    /* Strip domain / .local suffix */
    char *dot = strchr(raw, '.');
    if (dot) *dot = '\0';

    char clean[64];
    sanitize_label(raw, clean, sizeof(clean), true);
    if (!clean[0]) snprintf(clean, sizeof(clean), "markee");

    snprintf(out_short, short_cap, "%s", clean);
    snprintf(out_fqdn, fqdn_cap, "%s.local.", clean);
}

/* Collect local IPv4 addresses (network byte order) suitable for advertising. */
static size_t collect_ipv4_addrs(const char *bind_host, uint32_t *out, size_t max_out) {
    if (!out || max_out == 0) return 0;

    /* If bound to an explicit non-wildcard IPv4 address, advertise only that IP. */
    if (bind_host && *bind_host &&
        strcmp(bind_host, "0.0.0.0") != 0 &&
        strcmp(bind_host, "::") != 0) {
        struct in_addr explicit_ip;
        if (inet_pton(AF_INET, bind_host, &explicit_ip) == 1) {
            out[0] = explicit_ip.s_addr;
            return 1;
        }
    }

    struct ifaddrs *ifas = NULL;
    if (getifaddrs(&ifas) != 0 || !ifas) return 0;

    size_t count = 0;
    uint32_t link_local[MDNS_MAX_IPV4];
    size_t ll_count = 0;
    uint32_t loopback_ip = 0;

    for (struct ifaddrs *ifa = ifas; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP)) continue;
        const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
        uint32_t addr = sin->sin_addr.s_addr;
        uint32_t host_ord = ntohl(addr);

        if ((ifa->ifa_flags & IFF_LOOPBACK) || (host_ord >> 24) == 127U) {
            if (loopback_ip == 0) loopback_ip = addr;
            continue;
        }
        if ((host_ord >> 16) == 0xA9FEU) { /* 169.254.0.0/16 */
            if (ll_count < MDNS_MAX_IPV4) link_local[ll_count++] = addr;
            continue;
        }
        bool dup = false;
        for (size_t i = 0; i < count; i++) {
            if (out[i] == addr) { dup = true; break; }
        }
        if (!dup && count < max_out) {
            out[count++] = addr;
        }
    }
    freeifaddrs(ifas);

    if (count == 0 && ll_count > 0) {
        for (size_t i = 0; i < ll_count && count < max_out; i++) {
            out[count++] = link_local[i];
        }
    }
    if (count == 0 && loopback_ip != 0) {
        out[count++] = loopback_ip;
    }
    return count;
}

/* The explicit IPv4 bind address (network byte order), or 0 for a wildcard,
 * empty or non-IPv4 bind host. */
static uint32_t explicit_bind_ipv4(const char *bind_host) {
    if (!bind_host || !*bind_host) return 0;
    struct in_addr ip;
    if (inet_pton(AF_INET, bind_host, &ip) != 1) return 0;
    return ip.s_addr; /* 0.0.0.0 is INADDR_ANY, i.e. 0 */
}

/* Snapshot the UP IPv4 interface addresses. */
static size_t snapshot_ipv4_ifaces(MarkeeMdnsIfAddr *out, size_t max_out) {
    struct ifaddrs *ifas = NULL;
    if (getifaddrs(&ifas) != 0 || !ifas) return 0;
    size_t n = 0;
    for (struct ifaddrs *ifa = ifas; ifa && n < max_out; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP) || !ifa->ifa_name) continue;
        MarkeeMdnsIfAddr *e = &out[n++];
        memset(e, 0, sizeof(*e));
        snprintf(e->name, sizeof(e->name), "%s", ifa->ifa_name);
        e->addr = ((const struct sockaddr_in *)ifa->ifa_addr)->sin_addr.s_addr;
        if (ifa->ifa_netmask && ifa->ifa_netmask->sa_family == AF_INET) {
            e->netmask = ((const struct sockaddr_in *)ifa->ifa_netmask)->sin_addr.s_addr;
        }
        e->loopback = (ifa->ifa_flags & IFF_LOOPBACK) != 0;
        e->multicast = (ifa->ifa_flags & IFF_MULTICAST) != 0;
    }
    freeifaddrs(ifas);
    return n;
}

size_t mdns_iface_advert_addrs(const MarkeeMdnsIfAddr *ifs, size_t n, const char *iface,
                               uint32_t bind_ip, uint32_t *out, size_t max_out) {
    if (!ifs || !iface || !out || max_out == 0) return 0;
    size_t count = 0;
    for (size_t i = 0; i < n && count < max_out; i++) {
        if (strcmp(ifs[i].name, iface) != 0) continue;
        if (bind_ip != 0 && ifs[i].addr != bind_ip) continue;
        bool dup = false;
        for (size_t j = 0; j < count; j++) {
            if (out[j] == ifs[i].addr) { dup = true; break; }
        }
        if (!dup) out[count++] = ifs[i].addr;
    }
    return count;
}

const char *mdns_iface_for_peer(const MarkeeMdnsIfAddr *ifs, size_t n, uint32_t peer) {
    if (!ifs) return NULL;
    const char *best = NULL;
    uint32_t best_mask = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t mask = ifs[i].netmask;
        if (mask == 0) continue;
        if ((ifs[i].addr & mask) != (peer & mask)) continue;
        if (!best || ntohl(mask) > ntohl(best_mask)) {
            best = ifs[i].name;
            best_mask = mask;
        }
    }
    return best;
}

size_t mdns_build_query_packet(uint8_t *buf, size_t cap, uint16_t txid,
                               const char *qname, uint16_t qtype, bool unicast_resp) {
    if (!buf || cap < 16 || !qname || !*qname) return 0;
    memset(buf, 0, 12);
    write_u16_be(buf + 0, txid);
    write_u16_be(buf + 4, 1); /* QDCOUNT = 1 */

    size_t pos = 12;
    if (!encode_dotted_name(buf, cap, &pos, qname)) return 0;
    if (pos + 4 > cap) return 0;
    write_u16_be(buf + pos, qtype);
    write_u16_be(buf + pos + 2, (uint16_t)(DNS_CLASS_IN | (unicast_resp ? DNS_CLASS_QU : 0U)));
    pos += 4;
    return pos;
}

size_t mdns_build_response_packet(uint8_t *buf, size_t cap, uint16_t txid,
                                  const char *instance_name, const char *host_local,
                                  const uint32_t *ipv4_addrs, size_t ipv4_count,
                                  uint16_t port, int width, int height,
                                  bool auth_required, uint32_t ttl,
                                  bool include_services_ptr) {
    if (!buf || cap < 64 || !instance_name || !*instance_name || !host_local || !*host_local) {
        return 0;
    }

    memset(buf, 0, 12);
    write_u16_be(buf + 0, txid);
    write_u16_be(buf + 2, 0x8400U); /* QR=1 (response), AA=1 (authoritative) */

    uint16_t ancount = 0;
    uint16_t arcount = 0;
    size_t pos = 12;

    /* Optional _services._dns-sd._udp.local. PTR -> _markee._tcp.local. */
    if (include_services_ptr) {
        size_t rdlen_off = 0;
        if (!encode_dotted_name(buf, cap, &pos, MDNS_SERVICES_META) ||
            !append_rr_header(buf, cap, &pos, DNS_TYPE_PTR, DNS_CLASS_IN, ttl, &rdlen_off)) {
            return 0;
        }
        size_t rdata_start = pos;
        if (!encode_dotted_name(buf, cap, &pos, MARKEE_MDNS_SERVICE_TYPE)) return 0;
        write_u16_be(buf + rdlen_off, (uint16_t)(pos - rdata_start));
        ancount++;
    }

    /* Answer 1: _markee._tcp.local. PTR -> <instance>._markee._tcp.local. */
    {
        size_t rdlen_off = 0;
        if (!encode_dotted_name(buf, cap, &pos, MARKEE_MDNS_SERVICE_TYPE) ||
            !append_rr_header(buf, cap, &pos, DNS_TYPE_PTR, DNS_CLASS_IN, ttl, &rdlen_off)) {
            return 0;
        }
        size_t rdata_start = pos;
        if (!encode_instance_fqdn(buf, cap, &pos, instance_name)) return 0;
        write_u16_be(buf + rdlen_off, (uint16_t)(pos - rdata_start));
        ancount++;
    }

    /* Answer 2: <instance>._markee._tcp.local. SRV -> port + host_local */
    {
        size_t rdlen_off = 0;
        if (!encode_instance_fqdn(buf, cap, &pos, instance_name) ||
            !append_rr_header(buf, cap, &pos, DNS_TYPE_SRV,
                              (uint16_t)(DNS_CLASS_IN | DNS_CLASS_FLUSH), ttl, &rdlen_off)) {
            return 0;
        }
        size_t rdata_start = pos;
        if (pos + 6 > cap) return 0;
        write_u16_be(buf + pos, 0);     /* priority */
        write_u16_be(buf + pos + 2, 0); /* weight */
        write_u16_be(buf + pos + 4, port);
        pos += 6;
        if (!encode_dotted_name(buf, cap, &pos, host_local)) return 0;
        write_u16_be(buf + rdlen_off, (uint16_t)(pos - rdata_start));
        ancount++;
    }

    /* Answer 3: <instance>._markee._tcp.local. TXT */
    {
        size_t rdlen_off = 0;
        if (!encode_instance_fqdn(buf, cap, &pos, instance_name) ||
            !append_rr_header(buf, cap, &pos, DNS_TYPE_TXT,
                              (uint16_t)(DNS_CLASS_IN | DNS_CLASS_FLUSH), ttl, &rdlen_off)) {
            return 0;
        }
        size_t rdata_start = pos;
        char kv[4][32];
        snprintf(kv[0], sizeof(kv[0]), "w=%d", width);
        snprintf(kv[1], sizeof(kv[1]), "h=%d", height);
        snprintf(kv[2], sizeof(kv[2]), "auth=%d", auth_required ? 1 : 0);
        snprintf(kv[3], sizeof(kv[3]), "path=/ui");
        for (int i = 0; i < 4; i++) {
            size_t kl = strlen(kv[i]);
            if (pos + 1 + kl > cap) return 0;
            buf[pos++] = (uint8_t)kl;
            memcpy(buf + pos, kv[i], kl);
            pos += kl;
        }
        write_u16_be(buf + rdlen_off, (uint16_t)(pos - rdata_start));
        ancount++;
    }

    /* Additional: <host_local> A <ipv4> */
    for (size_t i = 0; i < ipv4_count; i++) {
        size_t rdlen_off = 0;
        if (!encode_dotted_name(buf, cap, &pos, host_local) ||
            !append_rr_header(buf, cap, &pos, DNS_TYPE_A, DNS_CLASS_IN, ttl, &rdlen_off)) {
            break;
        }
        if (pos + 4 > cap) return 0;
        memcpy(buf + pos, &ipv4_addrs[i], 4);
        pos += 4;
        write_u16_be(buf + rdlen_off, 4);
        arcount++;
    }

    write_u16_be(buf + 6, ancount);
    write_u16_be(buf + 10, arcount);
    return pos;
}

static void parse_txt_rdata(const uint8_t *rdata, size_t rdlen, MarkeeMdnsService *svc) {
    size_t p = 0;
    while (p < rdlen) {
        size_t slen = rdata[p++];
        if (p + slen > rdlen) break;
        if (slen > 0 && slen < 64) {
            char kv[64];
            memcpy(kv, rdata + p, slen);
            kv[slen] = '\0';
            if (strncmp(kv, "w=", 2) == 0) {
                int v = atoi(kv + 2);
                if (v > 0 && v <= 4096) svc->width = v;
            } else if (strncmp(kv, "h=", 2) == 0) {
                int v = atoi(kv + 2);
                if (v > 0 && v <= 4096) svc->height = v;
            } else if (strncmp(kv, "auth=", 5) == 0) {
                svc->auth_required = (strcmp(kv + 5, "1") == 0 || strcasecmp(kv + 5, "true") == 0);
            }
        }
        p += slen;
    }
}

bool mdns_parse_response_packet(const uint8_t *pkt, size_t len,
                                const char *expected_service_type,
                                MarkeeMdnsService *out_svc) {
    if (!pkt || len < 12 || !expected_service_type || !out_svc) return false;
    uint16_t flags = read_u16_be(pkt + 2);
    if ((flags & 0x8000U) == 0) return false; /* not a response */

    uint16_t qdcount = read_u16_be(pkt + 4);
    uint16_t ancount = read_u16_be(pkt + 6);
    uint16_t nscount = read_u16_be(pkt + 8);
    uint16_t arcount = read_u16_be(pkt + 10);
    size_t total_rr = (size_t)ancount + (size_t)nscount + (size_t)arcount;
    if (total_rr == 0 || total_rr > 128) return false;

    size_t pos = 12;
    char tmp_name[256];
    for (uint16_t q = 0; q < qdcount; q++) {
        if (!decode_dns_name(pkt, len, &pos, tmp_name, sizeof(tmp_name))) return false;
        if (pos + 4 > len) return false;
        pos += 4;
    }

    MarkeeMdnsService svc;
    memset(&svc, 0, sizeof(svc));
    bool saw_ptr = false;
    bool saw_srv = false;
    bool saw_goodbye = false;

    /* Collect A records in case they appear before SRV */
    struct {
        char host[128];
        char ip[64];
    } a_recs[16];
    size_t a_count = 0;

    for (size_t r = 0; r < total_rr; r++) {
        size_t name_off = pos;
        char rr_name[256];
        if (!decode_dns_name(pkt, len, &pos, rr_name, sizeof(rr_name))) return false;
        if (pos + 10 > len) return false;
        uint16_t rtype = read_u16_be(pkt + pos);
        uint32_t ttl = read_u32_be(pkt + pos + 4);
        uint16_t rdlen = read_u16_be(pkt + pos + 8);
        pos += 10;
        if (pos + rdlen > len) return false;
        size_t rdata_off = pos;
        pos += rdlen;

        if (rtype == DNS_TYPE_PTR && dns_name_equal(rr_name, expected_service_type)) {
            char inst[64] = {0};
            char suffix[192] = {0};
            if (decode_first_label_and_suffix(pkt, len, rdata_off,
                                              inst, sizeof(inst),
                                              suffix, sizeof(suffix)) &&
                dns_name_equal(suffix, expected_service_type)) {
                if (ttl == 0) {
                    saw_goodbye = true;
                } else {
                    snprintf(svc.name, sizeof(svc.name), "%s", inst);
                    saw_ptr = true;
                }
            }
        } else if (rtype == DNS_TYPE_SRV) {
            char inst[64] = {0};
            char suffix[192] = {0};
            if (rdlen >= 6 &&
                decode_first_label_and_suffix(pkt, len, name_off,
                                              inst, sizeof(inst),
                                              suffix, sizeof(suffix)) &&
                dns_name_equal(suffix, expected_service_type)) {
                if (ttl == 0) {
                    saw_goodbye = true;
                } else {
                    size_t target_pos = rdata_off + 6;
                    char target[128] = {0};
                    if (decode_dns_name(pkt, len, &target_pos, target, sizeof(target))) {
                        if (!svc.name[0]) snprintf(svc.name, sizeof(svc.name), "%s", inst);
                        svc.port = read_u16_be(pkt + rdata_off + 4);
                        snprintf(svc.host, sizeof(svc.host), "%s", target);
                        saw_srv = true;
                    }
                }
            }
        } else if (rtype == DNS_TYPE_TXT && ttl > 0) {
            char inst[64] = {0};
            char suffix[192] = {0};
            if (decode_first_label_and_suffix(pkt, len, name_off,
                                              inst, sizeof(inst),
                                              suffix, sizeof(suffix)) &&
                dns_name_equal(suffix, expected_service_type)) {
                parse_txt_rdata(pkt + rdata_off, rdlen, &svc);
            }
        } else if (rtype == DNS_TYPE_A && rdlen == 4 && ttl > 0) {
            if (a_count < 16) {
                struct in_addr in4;
                memcpy(&in4.s_addr, pkt + rdata_off, 4);
                if (inet_ntop(AF_INET, &in4, a_recs[a_count].ip, sizeof(a_recs[a_count].ip))) {
                    snprintf(a_recs[a_count].host, sizeof(a_recs[a_count].host), "%.127s", rr_name);
                    a_count++;
                }
            }
        }
    }

    if (saw_goodbye && !saw_srv) return false;
    if (!saw_srv || svc.port == 0) return false;
    (void)saw_ptr;

    for (size_t i = 0; i < a_count; i++) {
        if (dns_name_equal(a_recs[i].host, svc.host)) {
            snprintf(svc.ip, sizeof(svc.ip), "%s", a_recs[i].ip);
            break;
        }
    }

    *out_svc = svc;
    return true;
}

static int open_mdns_multicast_socket(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(MDNS_PORT);

    if (bind(fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
        close(fd);
        return -1;
    }

    unsigned char ttl = 255;
    unsigned char loop = 1;
    (void)setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    (void)setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    inet_pton(AF_INET, MDNS_GROUP_ADDR, &mreq.imr_multiaddr);
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    bool joined = (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) == 0);

    /* Also join on each multicast-capable IPv4 interface so multi-homed hosts work reliably. */
    struct ifaddrs *ifas = NULL;
    if (getifaddrs(&ifas) == 0 && ifas) {
        for (struct ifaddrs *ifa = ifas; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            if (!(ifa->ifa_flags & IFF_UP) || !(ifa->ifa_flags & IFF_MULTICAST)) continue;
            if (ifa->ifa_flags & IFF_LOOPBACK) continue;
            struct ip_mreq im;
            memset(&im, 0, sizeof(im));
            im.imr_multiaddr = mreq.imr_multiaddr;
            im.imr_interface = ((const struct sockaddr_in *)ifa->ifa_addr)->sin_addr;
            if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &im, sizeof(im)) == 0) {
                joined = true;
            }
        }
        freeifaddrs(ifas);
    }

    if (!joined) {
        /* Try loopback as last resort (e.g. offline/sandboxed host with only lo) */
        mreq.imr_interface.s_addr = htonl(INADDR_LOOPBACK);
        (void)setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
    }

    return fd;
}

/* Send an mDNS multicast packet out every UP multicast-capable IPv4 interface
 * (falling back to default routing / loopback when no LAN NIC is present).
 * For queries and other packets that carry no address records. */
static void send_multicast_all_ifaces(int fd, const uint8_t *pkt, size_t len) {
    struct sockaddr_in mcast;
    memset(&mcast, 0, sizeof(mcast));
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(MDNS_PORT);
    inet_pton(AF_INET, MDNS_GROUP_ADDR, &mcast.sin_addr);

    bool sent_any = false;
    struct ifaddrs *ifas = NULL;
    if (getifaddrs(&ifas) == 0 && ifas) {
        struct in_addr seen[MDNS_MAX_IPV4];
        size_t seen_count = 0;
        for (struct ifaddrs *ifa = ifas; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            if (!(ifa->ifa_flags & IFF_UP) || !(ifa->ifa_flags & IFF_MULTICAST)) continue;
            if (ifa->ifa_flags & IFF_LOOPBACK) continue;
            struct in_addr addr = ((const struct sockaddr_in *)ifa->ifa_addr)->sin_addr;
            bool dup = false;
            for (size_t i = 0; i < seen_count; i++) {
                if (seen[i].s_addr == addr.s_addr) { dup = true; break; }
            }
            if (dup) continue;
            if (seen_count < MDNS_MAX_IPV4) seen[seen_count++] = addr;
            if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &addr, sizeof(addr)) == 0 &&
                sendto(fd, pkt, len, 0, (const struct sockaddr *)&mcast, sizeof(mcast)) > 0) {
                sent_any = true;
            }
        }
        freeifaddrs(ifas);
    }

    if (!sent_any) {
        if (sendto(fd, pkt, len, 0, (const struct sockaddr *)&mcast, sizeof(mcast)) <= 0) {
            struct in_addr lo;
            lo.s_addr = htonl(INADDR_LOOPBACK);
            if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &lo, sizeof(lo)) == 0) {
                (void)sendto(fd, pkt, len, 0, (const struct sockaddr *)&mcast, sizeof(mcast));
            }
        }
    }
}

static size_t build_advertisement(const MarkeeMdnsAdvertiser *adv, uint8_t *pkt, size_t cap,
                                  uint16_t txid, uint32_t ttl, bool include_services_ptr,
                                  const uint32_t *ips, size_t ip_count) {
    return mdns_build_response_packet(
        pkt, cap, txid,
        adv->instance_name, adv->host_local,
        ips, ip_count, adv->port,
        adv->width, adv->height, adv->auth_required,
        ttl, include_services_ptr);
}

/* Multicast the advertisement out every UP multicast-capable IPv4 interface.
 * Each interface gets its own packet whose A records list only that
 * interface's addresses (RFC 6762 §6.2), so e.g. a Docker bridge address is
 * never announced on the LAN. Falls back to default routing / loopback with
 * every advertisable address when no LAN NIC carries one. */
static void send_multicast_per_iface(const MarkeeMdnsAdvertiser *adv, uint16_t txid,
                                     uint32_t ttl, bool include_services_ptr) {
    struct sockaddr_in mcast;
    memset(&mcast, 0, sizeof(mcast));
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(MDNS_PORT);
    inet_pton(AF_INET, MDNS_GROUP_ADDR, &mcast.sin_addr);

    MarkeeMdnsIfAddr ifs[MDNS_MAX_IFADDRS];
    size_t n = snapshot_ipv4_ifaces(ifs, MDNS_MAX_IFADDRS);
    uint32_t bind_ip = explicit_bind_ipv4(adv->bind_host);
    uint8_t pkt[1400];
    bool sent_any = false;

    for (size_t i = 0; i < n; i++) {
        if (ifs[i].loopback || !ifs[i].multicast) continue;
        bool seen = false; /* one packet per interface, not per address */
        for (size_t j = 0; j < i; j++) {
            if (strcmp(ifs[j].name, ifs[i].name) == 0) { seen = true; break; }
        }
        if (seen) continue;

        uint32_t ips[MDNS_MAX_IPV4];
        size_t ip_count = mdns_iface_advert_addrs(ifs, n, ifs[i].name, bind_ip,
                                                  ips, MDNS_MAX_IPV4);
        if (ip_count == 0) continue; /* bound to an address on another interface */
        size_t plen = build_advertisement(adv, pkt, sizeof(pkt), txid, ttl,
                                          include_services_ptr, ips, ip_count);
        if (plen == 0) continue;

        struct in_addr out_if;
        out_if.s_addr = ifs[i].addr;
        if (setsockopt(adv->sock_fd, IPPROTO_IP, IP_MULTICAST_IF, &out_if, sizeof(out_if)) == 0 &&
            sendto(adv->sock_fd, pkt, plen, 0, (const struct sockaddr *)&mcast, sizeof(mcast)) > 0) {
            sent_any = true;
        }
    }

    if (!sent_any) {
        uint32_t ips[MDNS_MAX_IPV4];
        size_t ip_count = collect_ipv4_addrs(adv->bind_host, ips, MDNS_MAX_IPV4);
        size_t plen = build_advertisement(adv, pkt, sizeof(pkt), txid, ttl,
                                          include_services_ptr, ips, ip_count);
        if (plen == 0) return;
        send_multicast_all_ifaces(adv->sock_fd, pkt, plen);
    }
}

/* Unicast the advertisement to dest, listing the addresses of the interface
 * whose subnet contains dest (falling back to every advertisable address). */
static void send_unicast_advertisement(const MarkeeMdnsAdvertiser *adv,
                                       const struct sockaddr_in *dest,
                                       uint16_t txid, uint32_t ttl,
                                       bool include_services_ptr) {
    MarkeeMdnsIfAddr ifs[MDNS_MAX_IFADDRS];
    size_t n = snapshot_ipv4_ifaces(ifs, MDNS_MAX_IFADDRS);
    uint32_t ips[MDNS_MAX_IPV4];
    size_t ip_count = 0;
    const char *iface = mdns_iface_for_peer(ifs, n, dest->sin_addr.s_addr);
    if (iface) {
        ip_count = mdns_iface_advert_addrs(ifs, n, iface, explicit_bind_ipv4(adv->bind_host),
                                           ips, MDNS_MAX_IPV4);
    }
    if (ip_count == 0) {
        ip_count = collect_ipv4_addrs(adv->bind_host, ips, MDNS_MAX_IPV4);
    }

    uint8_t pkt[1400];
    size_t plen = build_advertisement(adv, pkt, sizeof(pkt), txid, ttl,
                                      include_services_ptr, ips, ip_count);
    if (plen == 0) return;
    (void)sendto(adv->sock_fd, pkt, plen, 0, (const struct sockaddr *)dest, sizeof(*dest));
}

static void send_advertisement(const MarkeeMdnsAdvertiser *adv,
                               const struct sockaddr_in *dest,
                               uint16_t txid, uint32_t ttl,
                               bool include_services_ptr) {
    if (!dest) {
        send_multicast_per_iface(adv, txid, ttl, include_services_ptr);
    } else {
        send_unicast_advertisement(adv, dest, txid, ttl, include_services_ptr);
    }
}

static void handle_incoming_query(const MarkeeMdnsAdvertiser *adv,
                                  const uint8_t *pkt, size_t len,
                                  const struct sockaddr_in *src) {
    if (len < 12) return;
    uint16_t flags = read_u16_be(pkt + 2);
    if ((flags & 0x8000U) != 0) return; /* ignore responses */

    uint16_t txid = read_u16_be(pkt + 0);
    uint16_t qdcount = read_u16_be(pkt + 4);
    if (qdcount == 0 || qdcount > 64) return;

    char instance_fqdn[192];
    snprintf(instance_fqdn, sizeof(instance_fqdn), "%s.%s",
             adv->instance_name, MARKEE_MDNS_SERVICE_TYPE);

    bool should_reply = false;
    bool want_services_ptr = false;
    bool want_unicast = (ntohs(src->sin_port) != MDNS_PORT);

    size_t pos = 12;
    for (uint16_t q = 0; q < qdcount; q++) {
        char qname[256];
        if (!decode_dns_name(pkt, len, &pos, qname, sizeof(qname))) return;
        if (pos + 4 > len) return;
        uint16_t qtype = read_u16_be(pkt + pos);
        uint16_t qclass_raw = read_u16_be(pkt + pos + 2);
        pos += 4;

        bool qu = (qclass_raw & DNS_CLASS_QU) != 0;
        if (dns_name_equal(qname, MDNS_SERVICES_META) &&
            (qtype == DNS_TYPE_PTR || qtype == DNS_TYPE_ANY)) {
            should_reply = true;
            want_services_ptr = true;
            if (qu) want_unicast = true;
        } else if (dns_name_equal(qname, MARKEE_MDNS_SERVICE_TYPE) &&
                   (qtype == DNS_TYPE_PTR || qtype == DNS_TYPE_ANY)) {
            should_reply = true;
            if (qu) want_unicast = true;
        } else if (dns_name_equal(qname, instance_fqdn) &&
                   (qtype == DNS_TYPE_SRV || qtype == DNS_TYPE_TXT || qtype == DNS_TYPE_ANY)) {
            should_reply = true;
            if (qu) want_unicast = true;
        }
    }

    if (!should_reply) return;

    bool legacy_unicast = (ntohs(src->sin_port) != MDNS_PORT);
    send_advertisement(adv,
                       want_unicast ? src : NULL,
                       legacy_unicast ? txid : 0U,
                       legacy_unicast ? 10U : MDNS_DEFAULT_TTL,
                       want_services_ptr);
}

static void *advertiser_thread_main(void *arg) {
    MarkeeMdnsAdvertiser *adv = (MarkeeMdnsAdvertiser *)arg;

    /* Initial unsolicited announcement (RFC 6762 §8.3) */
    send_advertisement(adv, NULL, 0, MDNS_DEFAULT_TTL, false);
    double second_announce_at = monotonic_ms() + 1000.0;
    bool sent_second = false;

    uint8_t buf[1500];
    while (!atomic_load(&adv->stop_flag)) {
        if (!sent_second && monotonic_ms() >= second_announce_at) {
            send_advertisement(adv, NULL, 0, MDNS_DEFAULT_TTL, false);
            sent_second = true;
        }

        struct pollfd pfd = {.fd = adv->sock_fd, .events = POLLIN, .revents = 0};
        int rc = poll(&pfd, 1, 50);
        if (rc <= 0) continue;
        if (!(pfd.revents & POLLIN)) continue;

        struct sockaddr_in src;
        socklen_t srclen = sizeof(src);
        ssize_t n = recvfrom(adv->sock_fd, buf, sizeof(buf), 0,
                             (struct sockaddr *)&src, &srclen);
        if (n > 0) {
            handle_incoming_query(adv, buf, (size_t)n, &src);
        }
    }

    /* Goodbye packet (TTL=0) on clean shutdown */
    send_advertisement(adv, NULL, 0, 0, false);
    return NULL;
}

#if defined(__APPLE__)
static void DNSSD_API dnssd_register_cb(DNSServiceRef sdRef, DNSServiceFlags flags,
                                        DNSServiceErrorType errorCode, const char *name,
                                        const char *regtype, const char *domain, void *context) {
    (void)sdRef;
    (void)flags;
    (void)regtype;
    (void)domain;
    MarkeeMdnsAdvertiser *adv = (MarkeeMdnsAdvertiser *)context;
    if (errorCode == kDNSServiceErr_NoError && adv && name && *name && !adv->thread_started) {
        snprintf(adv->instance_name, sizeof(adv->instance_name), "%s", name);
    }
}

static void *dnssd_advertiser_thread_main(void *arg) {
    MarkeeMdnsAdvertiser *adv = (MarkeeMdnsAdvertiser *)arg;
    int fd = DNSServiceRefSockFD(adv->sd_ref);
    while (!atomic_load(&adv->stop_flag) && fd >= 0) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        int rc = poll(&pfd, 1, 50);
        if (rc <= 0) continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        if (pfd.revents & POLLIN) {
            if (DNSServiceProcessResult(adv->sd_ref) != kDNSServiceErr_NoError) break;
        }
    }
    return NULL;
}

static bool dnssd_advertiser_try_start(MarkeeMdnsAdvertiser *adv) {
    TXTRecordRef txt;
    TXTRecordCreate(&txt, 0, NULL);
    char wbuf[16], hbuf[16];
    snprintf(wbuf, sizeof(wbuf), "%d", adv->width);
    snprintf(hbuf, sizeof(hbuf), "%d", adv->height);
    const char *auth_val = adv->auth_required ? "1" : "0";
    const char *path_val = "/ui";
    TXTRecordSetValue(&txt, "w", (uint8_t)strlen(wbuf), wbuf);
    TXTRecordSetValue(&txt, "h", (uint8_t)strlen(hbuf), hbuf);
    TXTRecordSetValue(&txt, "auth", 1, auth_val);
    TXTRecordSetValue(&txt, "path", (uint8_t)strlen(path_val), path_val);

    uint32_t if_idx = kDNSServiceInterfaceIndexAny;
    if (strcmp(adv->bind_host, "127.0.0.1") == 0 || strcmp(adv->bind_host, "::1") == 0) {
        if_idx = kDNSServiceInterfaceIndexLocalOnly;
    }

    DNSServiceRef sd = NULL;
    DNSServiceErrorType err = DNSServiceRegister(
        &sd, 0, if_idx, adv->instance_name, "_markee._tcp", NULL, NULL,
        htons(adv->port), TXTRecordGetLength(&txt), TXTRecordGetBytesPtr(&txt),
        dnssd_register_cb, adv);
    TXTRecordDeallocate(&txt);
    if (err != kDNSServiceErr_NoError || !sd) return false;

    adv->sd_ref = sd;
    adv->using_dnssd = true;

    /* Process the initial registration acknowledgement synchronously (typically <2 ms)
     * so mdns_advertiser_name() reflects any mDNSResponder collision rename immediately. */
    int fd = DNSServiceRefSockFD(sd);
    if (fd >= 0) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        if (poll(&pfd, 1, 50) > 0 && (pfd.revents & POLLIN)) {
            (void)DNSServiceProcessResult(sd);
        }
    }

    if (pthread_create(&adv->thread, NULL, dnssd_advertiser_thread_main, adv) != 0) {
        DNSServiceRefDeallocate(adv->sd_ref);
        adv->sd_ref = NULL;
        adv->using_dnssd = false;
        return false;
    }
    adv->thread_started = true;
    return true;
}
#endif

MarkeeMdnsAdvertiser *mdns_advertiser_start(const MarkeeMdnsConfig *cfg) {
    if (!cfg || cfg->port == 0) return NULL;

    MarkeeMdnsAdvertiser *adv = calloc(1, sizeof(*adv));
    if (!adv) return NULL;

    adv->sock_fd = -1;
    atomic_init(&adv->stop_flag, false);
    adv->port = cfg->port;
    adv->width = cfg->width;
    adv->height = cfg->height;
    adv->auth_required = cfg->auth_required;
    if (cfg->bind_host && *cfg->bind_host) {
        snprintf(adv->bind_host, sizeof(adv->bind_host), "%s", cfg->bind_host);
    }

    char short_host[64];
    detect_local_hostname(short_host, sizeof(short_host),
                          adv->host_local, sizeof(adv->host_local));

    if (cfg->instance_name && *cfg->instance_name) {
        sanitize_label(cfg->instance_name, adv->instance_name, sizeof(adv->instance_name), false);
    }
    if (!adv->instance_name[0]) {
        char def_name[64];
        snprintf(def_name, sizeof(def_name), "markee-%.55s", short_host);
        sanitize_label(def_name, adv->instance_name, sizeof(adv->instance_name), false);
    }

#if defined(__APPLE__)
    if (dnssd_advertiser_try_start(adv)) {
        return adv;
    }
#endif

    int fd = open_mdns_multicast_socket();
    if (fd < 0) {
        free(adv);
        return NULL;
    }
    adv->sock_fd = fd;

    if (pthread_create(&adv->thread, NULL, advertiser_thread_main, adv) != 0) {
        close(adv->sock_fd);
        free(adv);
        return NULL;
    }
    adv->thread_started = true;
    return adv;
}

const char *mdns_advertiser_name(const MarkeeMdnsAdvertiser *adv) {
    return adv ? adv->instance_name : "";
}

void mdns_advertiser_stop(MarkeeMdnsAdvertiser *adv) {
    if (!adv) return;
    atomic_store(&adv->stop_flag, true);
    if (adv->thread_started) {
        pthread_join(adv->thread, NULL);
    }
#if defined(__APPLE__)
    if (adv->using_dnssd && adv->sd_ref) {
        DNSServiceRefDeallocate(adv->sd_ref);
        adv->sd_ref = NULL;
    }
#endif
    if (adv->sock_fd >= 0) {
        close(adv->sock_fd);
    }
    free(adv);
}

static void merge_discovered(MarkeeMdnsService *list, size_t *count, size_t max_results,
                             const MarkeeMdnsService *cand, const struct sockaddr_in *src) {
    MarkeeMdnsService item = *cand;
    if (!item.ip[0] && src) {
        (void)inet_ntop(AF_INET, &src->sin_addr, item.ip, sizeof(item.ip));
    }
    if (!item.ip[0] && !item.host[0]) return;

    for (size_t i = 0; i < *count; i++) {
        bool same_name = item.name[0] && list[i].name[0] &&
                         strcasecmp(item.name, list[i].name) == 0;
        bool same_endpoint = item.ip[0] && list[i].ip[0] &&
                             strcmp(item.ip, list[i].ip) == 0 &&
                             item.port == list[i].port;
        if (same_name || same_endpoint) {
            if (!list[i].ip[0] && item.ip[0]) {
                snprintf(list[i].ip, sizeof(list[i].ip), "%s", item.ip);
            }
            if (list[i].width == 0 && item.width > 0) list[i].width = item.width;
            if (list[i].height == 0 && item.height > 0) list[i].height = item.height;
            if (item.auth_required) list[i].auth_required = true;
            return;
        }
    }
    if (*count < max_results) {
        list[(*count)++] = item;
    }
}

static size_t find_match(const MarkeeMdnsService *list, size_t count,
                         MarkeeMdnsMatchFn match, void *ctx) {
    for (size_t i = 0; i < count; i++) {
        if (list[i].port == 0 || (!list[i].ip[0] && !list[i].host[0])) continue;
        if (!match || match(&list[i], ctx)) return i;
    }
    return SIZE_MAX;
}

#if defined(__APPLE__)
typedef struct DnssdDiscoverCtx DnssdDiscoverCtx;

typedef struct {
    DnssdDiscoverCtx *ctx;
    DNSServiceRef resolve_ref;
    DNSServiceRef addr_ref;
    uint32_t if_index;
    MarkeeMdnsService svc;
} DnssdSlot;

struct DnssdDiscoverCtx {
    DNSServiceRef conn;
    DNSServiceRef browse_ref;
    DnssdSlot slots[MARKEE_MDNS_MAX_RESULTS];
    size_t slot_count;
    MarkeeMdnsService *out_services;
    size_t max_results;
    size_t found;
};

static void DNSSD_API dnssd_addr_cb(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                    DNSServiceErrorType errorCode, const char *hostname,
                                    const struct sockaddr *address, uint32_t ttl, void *context) {
    (void)sdRef;
    (void)flags;
    (void)interfaceIndex;
    (void)hostname;
    (void)ttl;
    DnssdSlot *slot = (DnssdSlot *)context;
    if (!slot || !slot->ctx || errorCode != kDNSServiceErr_NoError || !address) return;
    if (address->sa_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)address;
        if (inet_ntop(AF_INET, &sin->sin_addr, slot->svc.ip, sizeof(slot->svc.ip))) {
            merge_discovered(slot->ctx->out_services, &slot->ctx->found, slot->ctx->max_results,
                             &slot->svc, sin);
        }
    }
}

static void DNSSD_API dnssd_resolve_cb(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                       DNSServiceErrorType errorCode, const char *fullname,
                                       const char *hosttarget, uint16_t port, uint16_t txtLen,
                                       const unsigned char *txtRecord, void *context) {
    (void)sdRef;
    (void)flags;
    (void)fullname;
    DnssdSlot *slot = (DnssdSlot *)context;
    if (!slot || !slot->ctx || errorCode != kDNSServiceErr_NoError || !hosttarget) return;

    snprintf(slot->svc.host, sizeof(slot->svc.host), "%s", hosttarget);
    size_t hlen = strlen(slot->svc.host);
    while (hlen > 0 && slot->svc.host[hlen - 1] == '.') {
        slot->svc.host[--hlen] = '\0';
    }
    slot->svc.port = ntohs(port);
    if (txtRecord && txtLen > 0) {
        parse_txt_rdata(txtRecord, txtLen, &slot->svc);
    }
    merge_discovered(slot->ctx->out_services, &slot->ctx->found, slot->ctx->max_results, &slot->svc, NULL);

    if (!slot->addr_ref) {
        slot->addr_ref = slot->ctx->conn;
        if (DNSServiceGetAddrInfo(&slot->addr_ref, kDNSServiceFlagsShareConnection, interfaceIndex,
                                  kDNSServiceProtocol_IPv4, hosttarget, dnssd_addr_cb, slot) !=
            kDNSServiceErr_NoError) {
            slot->addr_ref = NULL;
        }
    }
}

static void DNSSD_API dnssd_browse_cb(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                      DNSServiceErrorType errorCode, const char *serviceName,
                                      const char *regtype, const char *replyDomain, void *context) {
    (void)sdRef;
    DnssdDiscoverCtx *ctx = (DnssdDiscoverCtx *)context;
    if (!ctx || errorCode != kDNSServiceErr_NoError || !(flags & kDNSServiceFlagsAdd) || !serviceName) return;

    for (size_t i = 0; i < ctx->slot_count; i++) {
        if (strcasecmp(ctx->slots[i].svc.name, serviceName) == 0 &&
            ctx->slots[i].if_index == interfaceIndex) {
            return;
        }
    }
    if (ctx->slot_count >= MARKEE_MDNS_MAX_RESULTS) return;

    DnssdSlot *slot = &ctx->slots[ctx->slot_count++];
    memset(slot, 0, sizeof(*slot));
    slot->ctx = ctx;
    slot->if_index = interfaceIndex;
    snprintf(slot->svc.name, sizeof(slot->svc.name), "%s", serviceName);

    slot->resolve_ref = ctx->conn;
    if (DNSServiceResolve(&slot->resolve_ref, kDNSServiceFlagsShareConnection, interfaceIndex,
                          serviceName, regtype, replyDomain, dnssd_resolve_cb, slot) !=
        kDNSServiceErr_NoError) {
        slot->resolve_ref = NULL;
    }
}

static bool dnssd_discover_try(MarkeeMdnsService *out_services, size_t max_results, int timeout_ms,
                               bool early_stop, MarkeeMdnsMatchFn match, void *match_ctx,
                               size_t *match_index, size_t *out_found) {
    DNSServiceRef conn = NULL;
    if (DNSServiceCreateConnection(&conn) != kDNSServiceErr_NoError || !conn) return false;

    DnssdDiscoverCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.conn = conn;
    ctx.out_services = out_services;
    ctx.max_results = max_results;

    ctx.browse_ref = conn;
    if (DNSServiceBrowse(&ctx.browse_ref, kDNSServiceFlagsShareConnection, 0,
                         "_markee._tcp", NULL, dnssd_browse_cb, &ctx) != kDNSServiceErr_NoError) {
        DNSServiceRefDeallocate(conn);
        return false;
    }

    int fd = DNSServiceRefSockFD(conn);
    double deadline = monotonic_ms() + (double)timeout_ms;
    while (fd >= 0) {
        double now = monotonic_ms();
        if (now >= deadline) break;

        int wait_ms = (int)(deadline - now);
        if (wait_ms > 50) wait_ms = 50;
        if (wait_ms < 1) wait_ms = 1;

        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        int rc = poll(&pfd, 1, wait_ms);
        if (rc > 0) {
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            if (pfd.revents & POLLIN) {
                if (DNSServiceProcessResult(conn) != kDNSServiceErr_NoError) break;
            }
        }

        if (early_stop) {
            size_t m = find_match(out_services, ctx.found, match, match_ctx);
            if (m != SIZE_MAX) {
                if (out_services[m].ip[0]) break;
                double settle = monotonic_ms() + (double)MARKEE_MDNS_SETTLE_MS;
                if (settle < deadline) deadline = settle;
            }
        }
    }

    for (size_t i = 0; i < ctx.slot_count; i++) {
        if (ctx.slots[i].addr_ref) DNSServiceRefDeallocate(ctx.slots[i].addr_ref);
        if (ctx.slots[i].resolve_ref) DNSServiceRefDeallocate(ctx.slots[i].resolve_ref);
    }
    DNSServiceRefDeallocate(ctx.browse_ref);
    DNSServiceRefDeallocate(conn);

    if (match_index) *match_index = find_match(out_services, ctx.found, match, match_ctx);
    *out_found = ctx.found;
    return true;
}
#endif

static size_t discover_impl(MarkeeMdnsService *out_services, size_t max_results, int timeout_ms,
                            bool early_stop, MarkeeMdnsMatchFn match, void *match_ctx,
                            size_t *match_index) {
    if (match_index) *match_index = SIZE_MAX;
    if (!out_services || max_results == 0) return 0;
    if (timeout_ms < 50) timeout_ms = 50;
    if (timeout_ms > 10000) timeout_ms = 10000;

#if defined(__APPLE__)
    size_t dnssd_found = 0;
    if (dnssd_discover_try(out_services, max_results, timeout_ms, early_stop,
                           match, match_ctx, match_index, &dnssd_found)) {
        return dnssd_found;
    }
#endif

    int ufd = socket(AF_INET, SOCK_DGRAM, 0);
    if (ufd < 0) return 0;

    unsigned char ttl = 255;
    unsigned char loop = 1;
    (void)setsockopt(ufd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    (void)setsockopt(ufd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

    /* Best-effort multicast listener on 5353 to also catch responders that ignore QU. */
    int mfd = open_mdns_multicast_socket();

    uint8_t qpkt[256];
    uint16_t txid = (uint16_t)(getpid() & 0xFFFF);
    size_t qlen = mdns_build_query_packet(qpkt, sizeof(qpkt), txid,
                                          MARKEE_MDNS_SERVICE_TYPE, DNS_TYPE_PTR, true);
    if (qlen == 0) {
        close(ufd);
        if (mfd >= 0) close(mfd);
        return 0;
    }

    send_multicast_all_ifaces(ufd, qpkt, qlen);

    double start = monotonic_ms();
    double deadline = start + (double)timeout_ms;
    double retry_at = start + 300.0;
    bool sent_retry = false;
    size_t found = 0;
    uint8_t buf[1500];

    for (;;) {
        double now = monotonic_ms();
        if (now >= deadline) break;
        if (!sent_retry && now >= retry_at && found == 0) {
            send_multicast_all_ifaces(ufd, qpkt, qlen);
            sent_retry = true;
        }

        int wait_ms = (int)(deadline - now);
        if (wait_ms > 100) wait_ms = 100;
        if (wait_ms < 1) wait_ms = 1;

        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = ufd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        if (mfd >= 0) {
            pfds[1].fd = mfd;
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }

        int rc = poll(pfds, nfds, wait_ms);
        if (rc <= 0) continue;

        for (nfds_t i = 0; i < nfds; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            struct sockaddr_in src;
            socklen_t srclen = sizeof(src);
            ssize_t n = recvfrom(pfds[i].fd, buf, sizeof(buf), 0,
                                 (struct sockaddr *)&src, &srclen);
            if (n <= 0) continue;
            MarkeeMdnsService svc;
            if (mdns_parse_response_packet(buf, (size_t)n, MARKEE_MDNS_SERVICE_TYPE, &svc)) {
                merge_discovered(out_services, &found, max_results, &svc, &src);
            }
        }

        if (early_stop) {
            size_t m = find_match(out_services, found, match, match_ctx);
            if (m != SIZE_MAX) {
                if (out_services[m].ip[0]) break; /* Fully resolved: done */
                /* Hostname only: give the A record a short window to arrive. */
                double settle = monotonic_ms() + (double)MARKEE_MDNS_SETTLE_MS;
                if (settle < deadline) deadline = settle;
            }
        }
    }

    if (match_index) *match_index = find_match(out_services, found, match, match_ctx);

    close(ufd);
    if (mfd >= 0) close(mfd);
    return found;
}

size_t mdns_discover(MarkeeMdnsService *out_services, size_t max_results, int timeout_ms) {
    return discover_impl(out_services, max_results, timeout_ms, false, NULL, NULL, NULL);
}

size_t mdns_discover_until(MarkeeMdnsService *out_services, size_t max_results, int timeout_ms,
                           MarkeeMdnsMatchFn match, void *match_ctx, size_t *match_index) {
    return discover_impl(out_services, max_results, timeout_ms, true, match, match_ctx, match_index);
}
