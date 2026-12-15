/* Haku networking: loopback, IPv4, ICMP echo, UDP and a small TCP subset.
 *
 * Everything is statically allocated so the same object compiles into both
 * kernels without depending on either heap implementation. Packet queues use
 * 1-based indices (0 means empty), which keeps the free list and the per-
 * socket receive queues one uint32_t wide each.
 */
#include "net.h"

#define ETHERTYPE_IP      0x0800u
#define ETHERTYPE_ARP     0x0806u
#define ARP_HARDWARE_ETH  1u
#define ARP_REQUEST       1u
#define ARP_REPLY         2u
#define IPV4_VERSION_IHL  0x45u
#define IPV4_TTL          64u
#define TCP_FLAG_FIN      0x01u
#define TCP_FLAG_SYN      0x02u
#define TCP_FLAG_RST      0x04u
#define TCP_FLAG_ACK      0x10u
#define TCP_FLAG_PSH      0x08u
#define ICMP_ECHO_REQUEST 8u
#define ICMP_ECHO_REPLY   0u
#define ICMP_HEADER_BYTES 8u

#define PKT_NONE          0u
#define INVALID_SOCKET    (-1)
#define RX_HEADER_BYTES   8u       /* source IP, source port, padding */

/* A wire connection keeps one unacknowledged segment cached and replays it
 * when the driver polls `NET_TCP_RETRY_POLLS` times without an ACK. The wait
 * is a bounded poll count rather than a clock because the stack has no timer
 * callback; the driver polls in a tight loop, so the bound is deterministic. */
#define NET_TCP_RETRY_POLLS 1024u
#define NET_TCP_RETRIES     4u
#define NET_TCP_EPHEMERAL   49152u

typedef struct {
    uint32_t next;
    uint32_t length;
    uint8_t data[NET_PKT_SIZE];
} net_buf_t;

typedef struct {
    int used;
    char name[NET_IFNAME_LEN];
    uint8_t mac[6];
    uint32_t ip;
    uint32_t mask;
    uint32_t gateway;
    uint32_t mtu;
    int (*transmit)(uint32_t iface, const uint8_t *frame, uint32_t length);
} net_iface_t;

typedef struct {
    int used;
    int domain;
    int type;
    int protocol;
    uint32_t local_ip;
    uint32_t remote_ip;
    uint16_t local_port;
    uint16_t remote_port;
    uint32_t state;
    uint32_t rx_head;
    uint32_t rx_tail;
    int peer;
    int pending[NET_MAX_BACKLOG];
    uint32_t pending_count;
    uint32_t seq;
    uint32_t ack;
    int shut_read;
    int shut_write;
} net_socket_t;

static net_buf_t packets[NET_PKT_COUNT];
static net_iface_t interfaces[NET_MAX_IFACES];
static net_socket_t sockets[NET_MAX_SOCKETS];
static uint32_t free_list;
static uint32_t tx_depth;
static uint32_t ping_reply_seen;
static uint32_t echo_reply_seen;
/* Four neighbours is enough for a self-test that talks to one gateway. The
 * lookup is a deliberate linear scan over that fixed size: it is shorter than
 * a hash would be, and the bounds are a compile-time constant. */
static struct {
    int used;
    uint32_t ip;
    uint8_t mac[6];
} arp_cache[4];
static uint32_t stat_packets;
static uint32_t stat_dropped;
static int initialised;

/* The single outstanding segment a wire TCP socket may have on the link. The
 * stack is a bounded subset with one in-flight segment per stack, so keeping
 * the last transmitted frame here (and replaying it) needs no allocation and
 * no per-socket payload buffer. */
static uint8_t tcp_tx_frame[NET_PKT_SIZE];
static uint32_t tcp_tx_length;
static uint32_t tcp_tx_wait;
static uint32_t tcp_tx_retries;
static uint32_t tcp_retransmits;
static int tcp_tx_id = INVALID_SOCKET;

/* -------------------------------------------------------------- utilities */

uint16_t net_htons(uint16_t value) {
    return (uint16_t)((value >> 8) | (value << 8));
}

uint32_t net_htonl(uint32_t value) {
    return ((value & 0xFFu) << 24) | ((value & 0xFF00u) << 8) |
           ((value >> 8) & 0xFF00u) | ((value >> 24) & 0xFFu);
}

uint16_t net_checksum(const void *data, uint32_t length) {
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t sum = 0;
    uint32_t i;

    for (i = 0; i + 1u < length; i += 2u)
        sum += ((uint32_t)bytes[i] << 8) | bytes[i + 1u];
    if (i < length) sum += (uint32_t)bytes[i] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)(~sum & 0xFFFFu);
}

/* Accumulate big-endian 16-bit words into a running one's-complement sum.
 * TCP's checksum covers the segment plus a pseudo-header, so it cannot use
 * net_checksum() (which returns the complement of one buffer). */
static void put16(uint8_t *at, uint16_t value);
static void put32(uint8_t *at, uint32_t value);

static uint32_t checksum_add(uint32_t sum, const uint8_t *bytes,
                             uint32_t length) {
    uint32_t i;

    for (i = 0; i + 1u < length; i += 2u)
        sum += ((uint32_t)bytes[i] << 8) | bytes[i + 1u];
    if (i < length) sum += (uint32_t)bytes[i] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return sum;
}

static uint16_t tcp_checksum(uint32_t source, uint32_t destination,
                             const uint8_t *segment, uint32_t length) {
    uint8_t pseudo[12];
    uint32_t sum;

    put32(pseudo, source);
    put32(pseudo + 4, destination);
    pseudo[8] = 0;
    pseudo[9] = NET_IPPROTO_TCP;
    put16(pseudo + 10, net_htons((uint16_t)length));
    sum = checksum_add(0, pseudo, sizeof(pseudo));
    sum = checksum_add(sum, segment, length);
    return (uint16_t)(~sum & 0xFFFFu);
}

static uint32_t pkt_alloc(void) {
    uint32_t index;

    if (!free_list) return PKT_NONE;
    index = free_list - 1u;
    free_list = packets[index].next;
    packets[index].next = PKT_NONE;
    packets[index].length = 0;
    return index + 1u;
}

static void pkt_free(uint32_t entry) {
    uint32_t index = entry - 1u;

    if (!entry || entry > NET_PKT_COUNT) return;
    packets[index].next = free_list;
    free_list = entry;
}

static void queue_push(uint32_t *head, uint32_t *tail, uint32_t entry) {
    if (!*head) {
        *head = entry;
    } else {
        packets[*tail - 1u].next = entry;
    }
    *tail = entry;
    packets[entry - 1u].next = PKT_NONE;
}

static uint32_t queue_pop(uint32_t *head, uint32_t *tail) {
    uint32_t entry = *head;

    if (!entry) return PKT_NONE;
    *head = packets[entry - 1u].next;
    if (!*head) *tail = PKT_NONE;
    packets[entry - 1u].next = PKT_NONE;
    return entry;
}

/* Store the integer in little-endian byte order, so callers can pass a
 * net_htons()/net_htonl() value and get the network byte order on the wire. */
static void put16(uint8_t *at, uint16_t value) {
    at[0] = (uint8_t)value;
    at[1] = (uint8_t)(value >> 8);
}

static void put32(uint8_t *at, uint32_t value) {
    for (uint32_t i = 0; i < 4; i++)
        at[i] = (uint8_t)(value >> (i * 8u));
}

/* A host-order 32-bit TCP sequence field is big-endian on the wire, unlike an
 * IPv4 address, which this file stores as the wire bytes in a uint32. Keep
 * the two conversions separate so neither call site has to remember which
 * representation its value is in. */
static void put32_be(uint8_t *at, uint32_t value) {
    for (uint32_t i = 0; i < 4; i++)
        at[i] = (uint8_t)(value >> ((3u - i) * 8u));
}

static uint32_t get32_be(const uint8_t *at) {
    return ((uint32_t)at[0] << 24) | ((uint32_t)at[1] << 16) |
           ((uint32_t)at[2] << 8) | at[3];
}

static uint16_t get16(const uint8_t *at) {
    return (uint16_t)((uint16_t)at[0] | ((uint16_t)at[1] << 8));
}

static uint32_t get32(const uint8_t *at) {
    return (uint32_t)at[0] | ((uint32_t)at[1] << 8) |
           ((uint32_t)at[2] << 16) | ((uint32_t)at[3] << 24);
}

static int valid_socket(int id) {
    return id >= 0 && id < (int)NET_MAX_SOCKETS && sockets[id].used;
}

/* ------------------------------------------------------------- interfaces */

static int loopback_transmit(uint32_t iface, const uint8_t *frame,
                             uint32_t length) {
    (void)iface;
    return net_receive(0, frame, length);
}

int net_init(void) {
    net_iface_t *loop;

    if (initialised) return NET_OK;
    for (uint32_t i = 0; i < NET_PKT_COUNT; i++)
        packets[i].next = i + 2u <= NET_PKT_COUNT ? i + 2u : PKT_NONE;
    free_list = 1u;
    for (uint32_t i = 0; i < NET_MAX_SOCKETS; i++)
        memset(&sockets[i], 0, sizeof(sockets[i]));
    memset(interfaces, 0, sizeof(interfaces));
    stat_packets = 0;
    stat_dropped = 0;
    ping_reply_seen = 0;
    tcp_tx_id = INVALID_SOCKET;
    tcp_tx_length = 0;
    tcp_tx_wait = 0;
    tcp_tx_retries = 0;
    tcp_retransmits = 0;

    loop = &interfaces[0];
    loop->used = 1;
    memcpy(loop->name, "lo", 3);
    memset(loop->mac, 0, sizeof(loop->mac));
    loop->ip = net_htonl(0x7F000001u);
    loop->mask = net_htonl(0xFF000000u);
    loop->gateway = 0;
    loop->mtu = NET_PKT_SIZE - 54u;
    loop->transmit = loopback_transmit;
    initialised = 1;
    return NET_OK;
}

int net_iface_register(const char *name, const uint8_t mac[6], uint32_t ip,
                       uint32_t mask, uint32_t gateway, uint32_t mtu,
                       int (*transmit)(uint32_t, const uint8_t *, uint32_t)) {
    net_iface_t *iface;

    net_init();
    for (uint32_t i = 1; i < NET_MAX_IFACES; i++)
        if (!interfaces[i].used) {
            iface = &interfaces[i];
            iface->used = 1;
            for (uint32_t c = 0; c + 1u < NET_IFNAME_LEN && name[c]; c++)
                iface->name[c] = name[c];
            memcpy(iface->mac, mac, 6);
            iface->ip = ip;
            iface->mask = mask;
            iface->gateway = gateway;
            iface->mtu = mtu;
            iface->transmit = transmit;
            return (int)i;
        }
    return NET_ERR;
}

int net_iface_by_ip(uint32_t ip) {
    net_init();
    for (uint32_t i = 0; i < NET_MAX_IFACES; i++)
        if (interfaces[i].used &&
            (ip & interfaces[i].mask) == (interfaces[i].ip & interfaces[i].mask))
            return (int)i;
    return NET_ERR;
}

int net_iface_count(void) {
    uint32_t count = 0;
    net_init();
    for (uint32_t i = 0; i < NET_MAX_IFACES; i++)
        if (interfaces[i].used) count++;
    return (int)count;
}

const char *net_iface_name(int iface) {
    if (iface < 0 || iface >= (int)NET_MAX_IFACES) return "";
    return interfaces[iface].name;
}

uint32_t net_iface_ip(int iface) {
    if (iface < 0 || iface >= (int)NET_MAX_IFACES) return 0;
    return interfaces[iface].ip;
}

uint32_t net_iface_mask(int iface) {
    if (iface < 0 || iface >= (int)NET_MAX_IFACES) return 0;
    return interfaces[iface].mask;
}

uint32_t net_iface_gateway(int iface) {
    if (iface < 0 || iface >= (int)NET_MAX_IFACES) return 0;
    return interfaces[iface].gateway;
}

uint32_t net_iface_mtu(int iface) {
    if (iface < 0 || iface >= (int)NET_MAX_IFACES) return 0;
    return interfaces[iface].mtu;
}

void net_iface_mac(int iface, uint8_t mac[6]) {
    if (iface < 0 || iface >= (int)NET_MAX_IFACES) return;
    memcpy(mac, interfaces[iface].mac, 6);
}

/* Names are at most seven characters, so comparing up to the terminator is a
 * bounded loop rather than a strcmp the freestanding build would have to
 * provide. */
int net_iface_by_name(const char *name) {
    net_init();
    if (!name) return NET_ERR;
    for (uint32_t i = 0; i < NET_MAX_IFACES; i++) {
        uint32_t c = 0;
        if (!interfaces[i].used) continue;
        while (c < NET_IFNAME_LEN && name[c] &&
               name[c] == interfaces[i].name[c]) c++;
        if (c < NET_IFNAME_LEN && !name[c] && !interfaces[i].name[c])
            return (int)i;
    }
    return NET_ERR;
}

/* Re-address a registered interface. A mask of zero would make net_iface_by_ip
 * match every address, so it is rejected; a zero MTU keeps the driver's. */
int net_iface_configure(int iface, uint32_t ip, uint32_t mask,
                        uint32_t gateway, uint32_t mtu) {
    if (iface <= 0 || iface >= (int)NET_MAX_IFACES) return NET_ERR;
    if (!interfaces[iface].used) return NET_ERR;
    if (!ip || !mask) return NET_ERR;
    interfaces[iface].ip = ip;
    interfaces[iface].mask = mask;
    interfaces[iface].gateway = gateway;
    if (mtu) interfaces[iface].mtu = mtu;
    /* The addresses just changed, so every neighbour learned under the old
     * subnet is no longer meaningful. */
    memset(arp_cache, 0, sizeof(arp_cache));
    return NET_OK;
}

/* ------------------------------------------------------- boot configuration */

/* The file is a sequence of lines, one interface each:
 *
 *     # comment
 *     eth0 10.0.2.15/24 gw 10.0.2.2 mtu 1500
 *
 * A line names an interface and its address; `gw` and `mtu` are optional.
 * An unknown interface is ignored, which is what a Unix host does when its
 * configuration mentions an absent NIC. Parsing is byte-wise over the caller's
 * buffer: no copy, no allocation, and every loop is bounded by the buffer end
 * or by NET_IFNAME_LEN. */
static int config_space(char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

static int config_digit(char c) {
    return c >= '0' && c <= '9';
}

static int config_decimal(const char **cursor, const char *end, uint32_t *value) {
    uint32_t result = 0;
    const char *p = *cursor;

    if (p >= end || !config_digit(*p)) return 0;
    while (p < end && config_digit(*p)) {
        uint32_t digit = (uint32_t)(*p - '0');
        if (result > (0xFFFFFFFFu - digit) / 10u) return 0;
        result = result * 10u + digit;
        p++;
    }
    *cursor = p;
    *value = result;
    return 1;
}

/* Dotted quad to network byte order. Stops on the first byte that is not a
 * digit or a dot, so a trailing "/prefix" is left for the caller. */
static int config_ipv4(const char **cursor, const char *end, uint32_t *value) {
    uint32_t octets[4];
    uint32_t host;
    const char *p = *cursor;

    for (uint32_t i = 0; i < 4u; i++) {
        uint32_t octet;
        if (!config_decimal(&p, end, &octet) || octet > 255u) return 0;
        octets[i] = octet;
        if (i < 3u) {
            if (p >= end || *p != '.') return 0;
            p++;
        }
    }
    if (p < end && *p == '.') return 0;
    host = (octets[0] << 24) | (octets[1] << 16) | (octets[2] << 8) | octets[3];
    *value = net_htonl(host);
    *cursor = p;
    return 1;
}

static int config_prefix_mask(uint32_t prefix, uint32_t *mask) {
    uint32_t host;

    if (prefix > 32u) return 0;
    host = prefix ? (0xFFFFFFFFu << (32u - prefix)) : 0u;
    *mask = net_htonl(host);
    return 1;
}

int net_configure_text(const char *text, uint32_t length) {
    const char *p = text;
    const char *end = text + length;
    int applied = 0;

    if (!text) return NET_ERR;
    while (p < end) {
        const char *line_end = p;
        char name[NET_IFNAME_LEN];
        uint32_t name_length = 0;
        uint32_t ip = 0, mask = 0, gateway = 0, mtu = 0;
        int have_ip = 0, have_mask = 0;

        while (line_end < end && *line_end != '\n') line_end++;
        while (p < line_end && config_space(*p)) p++;
        if (p >= line_end || *p == '#') {
            p = line_end + (line_end < end);
            continue;
        }
        while (p < line_end && !config_space(*p) && *p != '#') {
            if (name_length + 1u < NET_IFNAME_LEN) name[name_length++] = *p;
            p++;
        }
        name[name_length] = 0;
        for (;;) {
            const char *word;
            uint32_t word_length = 0;
            uint32_t value;

            while (p < line_end && config_space(*p)) p++;
            if (p >= line_end || *p == '#') break;
            word = p;
            while (p < line_end && !config_space(*p) && *p != '#') p++, word_length++;
            if (word_length == 0) break;
            if (word_length == 2u && word[0] == 'g' && word[1] == 'w') {
                while (p < line_end && config_space(*p)) p++;
                if (!config_ipv4(&p, line_end, &gateway)) gateway = 0;
            } else if (word_length == 3u && memcmp(word, "mtu", 3) == 0) {
                while (p < line_end && config_space(*p)) p++;
                if (!config_decimal(&p, line_end, &value) || value == 0u) mtu = 0;
                else mtu = value;
            } else if (!have_ip) {
                const char *address = word;
                if (config_ipv4(&address, line_end, &ip)) {
                    have_ip = 1;
                    if (address < line_end && *address == '/') {
                        address++;
                        if (config_decimal(&address, line_end, &value))
                            have_mask = config_prefix_mask(value, &mask);
                    }
                }
            }
        }
        if (have_ip && !have_mask) (void)config_prefix_mask(24u, &mask);
        if (have_ip) {
            int iface = net_iface_by_name(name);
            if (iface > 0 &&
                net_iface_configure(iface, ip, mask, gateway, mtu) == NET_OK)
                applied++;
        }
        p = line_end + (line_end < end);
    }
    return applied ? applied : NET_ERR;
}

/* ------------------------------------------------------------ ifreq queries */

/* Linux's struct ifreq is a 16-byte name followed by a 16-byte union; the
 * union's first member is a sockaddr. Callers pass a 32-byte buffer. */
#define IFREQ_NAME_BYTES 16u
#define IFREQ_SIZE       32u
#define IFREQ_AF_INET    2u
#define IFREQ_ARPHRD_ETHER 1u
#define IFREQ_IFF_UP     0x1u
#define IFREQ_IFF_BROADCAST 0x2u
#define IFREQ_IFF_RUNNING 0x40u

static void ifreq_name(uint8_t *ifreq, const char *name) {
    uint32_t c;

    for (c = 0; c + 1u < IFREQ_NAME_BYTES && name[c]; c++) ifreq[c] = (uint8_t)name[c];
    while (c < IFREQ_NAME_BYTES) ifreq[c++] = 0;
}

static void ifreq_inet(uint8_t *slot, uint32_t address) {
    /* sockaddr: family (2, host order, like Linux), port (2, unused here),
     * address (network order) and padding. */
    put16(slot + 0, IFREQ_AF_INET);
    put16(slot + 2, 0);
    put32(slot + 4, address);
    memset(slot + 8, 0, 8);
}

int net_ifreq(int iface, uint32_t what, uint8_t *ifreq) {
    uint8_t *slot;

    if (!ifreq || iface < 0 || iface >= (int)NET_MAX_IFACES) return NET_ERR;
    if (!interfaces[iface].used) return NET_ERR;
    memset(ifreq, 0, IFREQ_SIZE);
    ifreq_name(ifreq, interfaces[iface].name);
    slot = ifreq + IFREQ_NAME_BYTES;
    switch (what) {
    case NET_IFREQ_FLAGS:
        put16(slot, (uint16_t)(IFREQ_IFF_UP | IFREQ_IFF_BROADCAST |
                               IFREQ_IFF_RUNNING));
        break;
    case NET_IFREQ_ADDR:
        ifreq_inet(slot, interfaces[iface].ip);
        break;
    case NET_IFREQ_NETMASK:
        ifreq_inet(slot, interfaces[iface].mask);
        break;
    case NET_IFREQ_HWADDR:
        put16(slot + 0, IFREQ_ARPHRD_ETHER);
        memcpy(slot + 2, interfaces[iface].mac, 6);
        break;
    case NET_IFREQ_MTU:
        put32(slot, interfaces[iface].mtu);
        break;
    default:
        return NET_ERR;
    }
    return NET_OK;
}

uint32_t net_echo_reply_seen(void) {
    return echo_reply_seen;
}

/* The loopback self-test sets this flag; clear it before a real-link test so
 * an ICMP echo reply from a NIC cannot be confused with the loopback one. */
void net_clear_echo_reply(void) {
    echo_reply_seen = 0;
}

static void frame_ethernet(uint8_t *frame, int iface, uint32_t destination);

/* Fill a complete Ethernet/IPv4/ICMP echo-request frame for a real interface.
 * All multi-byte fields use this file's network-order helpers, so the bytes
 * handed to a NIC are valid on the wire. Returns the frame length in bytes. */
uint32_t net_build_icmp_echo(int iface, uint32_t destination, uint8_t *frame) {
    uint8_t *ipv4 = frame + 14;
    uint8_t *icmp = ipv4 + 20;
    uint32_t length = 20u + ICMP_HEADER_BYTES + 8u;

    if (iface <= 0 || iface >= (int)NET_MAX_IFACES || !frame ||
        !interfaces[iface].used) return 0;
    memset(frame, 0, 14u + length);
    frame_ethernet(frame, iface, destination);
    icmp[0] = ICMP_ECHO_REQUEST;
    icmp[4] = 0x12u;
    icmp[5] = 0x34u;
    icmp[6] = 0xABu;
    icmp[7] = 0xCDu;
    for (uint32_t i = 0; i < 8u; i++) icmp[8u + i] = (uint8_t)('A' + i);
    put16(icmp + 2, net_htons(net_checksum(icmp, ICMP_HEADER_BYTES + 8u)));
    ipv4[0] = IPV4_VERSION_IHL;
    put16(ipv4 + 2, net_htons((uint16_t)length));
    put16(ipv4 + 4, net_htons(0x1234u));
    ipv4[8] = IPV4_TTL;
    ipv4[9] = NET_IPPROTO_ICMP;
    put32(ipv4 + 12, interfaces[iface].ip);
    put32(ipv4 + 16, destination);
    put16(ipv4 + 10, net_htons(net_checksum(ipv4, 20)));
    return 14u + length;
}

/* Fill the Ethernet header for an outbound IP frame. Loopback has no link
 * address, so its zero MAC stays as it was; on a real NIC a resolved ARP
 * neighbour supplies the destination and the interface supplies the source. */
static void frame_ethernet(uint8_t *frame, int iface, uint32_t destination) {
    uint8_t peer[6];

    memset(frame, 0, 14);
    if (iface > 0 && net_arp_resolved(iface, destination, peer))
        memcpy(frame, peer, 6);
    if (iface >= 0 && iface < (int)NET_MAX_IFACES)
        memcpy(frame + 6, interfaces[iface].mac, 6);
    put16(frame + 12, net_htons(ETHERTYPE_IP));
}

void net_arp_request(int iface, uint32_t ip) {
    /* Ethernet frames must carry at least 46 bytes of payload. A bare ARP
     * request is only 28 bytes, so pad to the 60-byte wire minimum: some
     * backends (notably QEMU's slirp) discard shorter frames as runts. */
    uint8_t frame[60];

    if (iface <= 0 || iface >= (int)NET_MAX_IFACES ||
        !interfaces[iface].used || !interfaces[iface].transmit)
        return;
    memset(frame, 0, sizeof(frame));
    memset(frame, 0xFF, 6);                        /* broadcast destination */
    memcpy(frame + 6, interfaces[iface].mac, 6);
    put16(frame + 12, net_htons(ETHERTYPE_ARP));
    put16(frame + 14, net_htons(ARP_HARDWARE_ETH));
    put16(frame + 16, net_htons(ETHERTYPE_IP));
    frame[18] = 6;
    frame[19] = 4;
    put16(frame + 20, net_htons(ARP_REQUEST));
    memcpy(frame + 22, interfaces[iface].mac, 6);
    put32(frame + 28, interfaces[iface].ip);
    put32(frame + 38, ip);
    (void)interfaces[iface].transmit((uint32_t)iface, frame, sizeof(frame));
}

int net_arp_resolved(int iface, uint32_t ip, uint8_t *mac) {
    if (iface <= 0) return 0;
    for (uint32_t i = 0; i < 4; i++)
        if (arp_cache[i].used && arp_cache[i].ip == ip) {
            if (mac) memcpy(mac, arp_cache[i].mac, 6);
            return 1;
        }
    return 0;
}

static void arp_input(int iface, const uint8_t *arp) {
    uint32_t ip;

    if (net_htons(get16(arp)) != ARP_HARDWARE_ETH ||
        net_htons(get16(arp + 2)) != ETHERTYPE_IP ||
        arp[4] != 6u || arp[5] != 4u ||
        net_htons(get16(arp + 6)) != ARP_REPLY) return;
    ip = get32(arp + 10);                          /* sender protocol address */
    if ((ip & interfaces[iface].mask) !=
        (interfaces[iface].ip & interfaces[iface].mask)) return;
    for (uint32_t i = 0; i < 4; i++)
        if (!arp_cache[i].used || arp_cache[i].ip == ip) {
            arp_cache[i].used = 1;
            arp_cache[i].ip = ip;
            memcpy(arp_cache[i].mac, arp + 8, 6);
            return;
        }
}

uint32_t net_stat_packets(void) { return stat_packets; }
uint32_t net_stat_dropped(void) { return stat_dropped; }

/* ----------------------------------------------------------------- sockets */

int net_socket(int domain, int type, int protocol) {
    net_init();
    if (domain != NET_AF_INET) return NET_ERR;
    if (type != NET_SOCK_STREAM && type != NET_SOCK_DGRAM &&
        type != NET_SOCK_RAW)
        return NET_ERR;
    for (int i = 0; i < (int)NET_MAX_SOCKETS; i++) {
        net_socket_t *s = &sockets[i];
        if (s->used) continue;
        memset(s, 0, sizeof(*s));
        s->used = 1;
        s->domain = domain;
        s->type = type;
        s->protocol = protocol;
        s->state = NET_CLOSED;
        s->peer = INVALID_SOCKET;
        s->seq = 1;
        s->ack = 1;
        return i;
    }
    return NET_ERR;
}

static int find_bound(uint32_t ip, uint16_t port, int type) {
    for (int i = 0; i < (int)NET_MAX_SOCKETS; i++)
        if (sockets[i].used && sockets[i].type == type &&
            sockets[i].local_port == port &&
            (!ip || sockets[i].local_ip == ip))
            return i;
    return NET_ERR;
}

/* A connected socket is identified by both endpoints: the listener and the
 * accepted child share the local port, so a data segment has to match the
 * remote port as well before it can be delivered. */
static int find_stream(uint32_t local_ip, uint16_t local_port,
                       uint32_t remote_ip, uint16_t remote_port) {
    for (int i = 0; i < (int)NET_MAX_SOCKETS; i++)
        if (sockets[i].used && sockets[i].type == NET_SOCK_STREAM &&
            sockets[i].local_ip == local_ip &&
            sockets[i].local_port == local_port &&
            sockets[i].remote_ip == remote_ip &&
            sockets[i].remote_port == remote_port)
            return i;
    return NET_ERR;
}

int net_bind(int id, uint32_t ip, uint16_t port) {
    net_socket_t *s;
    int iface;

    if (!valid_socket(id)) return NET_ERR;
    s = &sockets[id];
    if (s->state != NET_CLOSED) return NET_ERR;
    iface = net_iface_by_ip(ip);
    if (iface < 0) return NET_ERR;
    if (find_bound(ip, port, s->type) >= 0) return NET_ERR;
    s->local_ip = ip;
    s->local_port = port;
    s->state = NET_BOUND;
    return NET_OK;
}

int net_listen(int id, uint32_t backlog) {
    if (!valid_socket(id) || sockets[id].type != NET_SOCK_STREAM ||
        sockets[id].state != NET_BOUND)
        return NET_ERR;
    sockets[id].state = NET_LISTEN;
    if (backlog > NET_MAX_BACKLOG) backlog = NET_MAX_BACKLOG;
    sockets[id].pending_count = backlog;   /* capacity, not a count */
    return NET_OK;
}

static int tcp_emit(int id, uint32_t flags, const uint8_t *data,
                    uint32_t length);

int net_connect(int id, uint32_t ip, uint16_t port) {
    net_socket_t *s;
    net_socket_t *child;
    int listener;
    int iface;
    int accepted;
    uint32_t entry;
    uint8_t marker[1];

    if (!valid_socket(id)) return NET_ERR;
    s = &sockets[id];
    if (s->type != NET_SOCK_STREAM || s->state != NET_CLOSED) return NET_ERR;
    iface = net_iface_by_ip(ip);
    if (iface < 0) return NET_ERR;
    listener = find_bound(ip, port, NET_SOCK_STREAM);
    if (listener < 0) {
        /* No local listener, so this is a real connection: the SYN goes out
         * through the interface that owns the destination address and the
         * driver's polls replay it until the SYN-ACK arrives. The neighbour
         * cache is usually warm from the link probe; asking for the ARP reply
         * here lets the first retransmission complete a cold connect. */
        if (iface <= 0) return NET_ERR;
        s->local_ip = interfaces[iface].ip;
        s->local_port = (uint16_t)(NET_TCP_EPHEMERAL +
                                   (uint32_t)id * 17u);
        s->remote_ip = ip;
        s->remote_port = port;
        s->seq = 1;
        s->ack = 0;
        s->state = NET_SYN_SENT;
        s->peer = INVALID_SOCKET;
        if (!net_arp_resolved(iface, ip, 0)) net_arp_request(iface, ip);
        if (tcp_emit(id, TCP_FLAG_SYN, 0, 0) != NET_OK) {
            s->state = NET_CLOSED;
            return NET_ERR;
        }
        return NET_OK;
    }
    if (sockets[listener].state != NET_LISTEN) return NET_ERR;

    accepted = net_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
    if (accepted < 0) return NET_ERR;
    child = &sockets[accepted];
    child->local_ip = sockets[listener].local_ip;
    child->local_port = sockets[listener].local_port;
    child->remote_ip = ip;
    child->remote_port = (uint16_t)(1024u + (uint32_t)id * 17u);
    child->state = NET_ESTABLISHED;
    child->peer = id;
    child->seq = 100;
    child->ack = 1;

    s->local_ip = interfaces[iface].ip;
    s->local_port = child->remote_port;
    s->remote_ip = ip;
    s->remote_port = port;
    s->state = NET_ESTABLISHED;
    s->peer = accepted;
    s->seq = 1;
    s->ack = 100;

    /* The completed connection is queued on the listener as a one-byte
     * record holding the child's id; accept() pops it. */
    entry = pkt_alloc();
    if (entry == PKT_NONE) {
        net_close(accepted);
        s->state = NET_CLOSED;
        return NET_ERR;
    }
    marker[0] = (uint8_t)accepted;
    memcpy(packets[entry - 1u].data, marker, 1);
    packets[entry - 1u].length = 1;
    queue_push(&sockets[listener].rx_head, &sockets[listener].rx_tail, entry);
    return NET_OK;
}

int net_accept(int id, uint32_t *ip, uint16_t *port) {
    net_socket_t *listener;
    int child;

    if (!valid_socket(id) || sockets[id].state != NET_LISTEN) return NET_ERR;
    listener = &sockets[id];
    if (!listener->rx_head) return NET_ERR;
    {
        uint32_t entry = queue_pop(&listener->rx_head, &listener->rx_tail);
        uint32_t index = entry - 1u;

        if (entry == PKT_NONE) return NET_ERR;
        child = (int)packets[index].data[0];
        pkt_free(entry);
    }
    if (!valid_socket(child)) return NET_ERR;
    if (ip) *ip = sockets[child].remote_ip;
    if (port) *port = sockets[child].remote_port;
    return child;
}

int net_send(int id, const void *data, uint32_t length) {
    net_socket_t *s;

    if (!valid_socket(id) || sockets[id].shut_write) return NET_ERR;
    s = &sockets[id];
    if (s->type == NET_SOCK_STREAM) {
        if (s->state != NET_ESTABLISHED && s->state != NET_CLOSE_WAIT)
            return NET_ERR;
        return tcp_emit(id, TCP_FLAG_PSH | TCP_FLAG_ACK,
                        (const uint8_t *)data, length);
    }
    return net_sendto(id, data, length, s->remote_ip, s->remote_port);
}

int net_sendto(int id, const void *data, uint32_t length, uint32_t ip,
               uint16_t port) {
    net_socket_t *s;
    uint8_t frame[NET_PKT_SIZE];
    uint8_t *eth, *ipv4, *udp, *payload;
    uint32_t total, iface;

    if (!valid_socket(id) || sockets[id].type != NET_SOCK_DGRAM ||
        sockets[id].shut_write)
        return NET_ERR;
    s = &sockets[id];
    iface = net_iface_by_ip(ip);
    if (iface < 0 || length > NET_PKT_SIZE - 42u) return NET_ERR;
    if (!s->local_ip) s->local_ip = interfaces[iface].ip;
    if (!s->local_port) s->local_port = (uint16_t)(2048u + (uint32_t)id * 17u);

    memset(frame, 0, sizeof(frame));
    eth = frame;
    ipv4 = eth + 14;
    udp = ipv4 + 20;
    payload = udp + 8;
    memcpy(payload, data, length);
    total = 20u + 8u + length;

    frame_ethernet(frame, (int)iface, ip);
    ipv4[0] = IPV4_VERSION_IHL;
    put16(ipv4 + 2, net_htons((uint16_t)total));
    ipv4[8] = IPV4_TTL;
    ipv4[9] = NET_IPPROTO_UDP;
    put32(ipv4 + 12, s->local_ip);
    put32(ipv4 + 16, ip);
    put16(ipv4 + 10, net_htons(net_checksum(ipv4, 20)));
    put16(udp, net_htons(s->local_port));
    put16(udp + 2, net_htons(port));
    put16(udp + 4, net_htons((uint16_t)(8u + length)));
    put16(udp + 6, 0);             /* UDP checksum disabled, like a host that
                                    * has not enabled checksum offload yet */
    stat_packets++;
    return interfaces[iface].transmit((uint32_t)iface, frame, 14u + total);
}

static int deliver_payload(int id, uint32_t from_ip, uint16_t from_port,
                           const uint8_t *payload, uint32_t length) {
    net_socket_t *s;
    uint32_t entry;
    uint8_t *out;

    if (!valid_socket(id) || length > NET_PKT_SIZE - RX_HEADER_BYTES)
        return NET_ERR;
    s = &sockets[id];
    entry = pkt_alloc();
    if (entry == PKT_NONE) {
        stat_dropped++;
        return NET_ERR;
    }
    out = packets[entry - 1u].data;
    put32(out, from_ip);
    put16(out + 4, from_port);
    memcpy(out + RX_HEADER_BYTES, payload, length);
    packets[entry - 1u].length = RX_HEADER_BYTES + length;
    queue_push(&s->rx_head, &s->rx_tail, entry);
    return NET_OK;
}

static int net_recv_common(int id, void *data, uint32_t capacity,
                           uint32_t *ip, uint16_t *port) {
    net_socket_t *s;
    uint32_t entry;
    uint32_t length;

    if (!valid_socket(id) || sockets[id].shut_read) return NET_ERR;
    s = &sockets[id];
    entry = queue_pop(&s->rx_head, &s->rx_tail);
    if (entry == PKT_NONE) return 0;
    length = packets[entry - 1u].length;
    if (length < RX_HEADER_BYTES) {
        pkt_free(entry);
        return NET_ERR;
    }
    if (ip) *ip = get32(packets[entry - 1u].data);
    if (port) *port = get16(packets[entry - 1u].data + 4);
    length -= RX_HEADER_BYTES;
    if (length > capacity) length = capacity;
    memcpy(data, packets[entry - 1u].data + RX_HEADER_BYTES, length);
    pkt_free(entry);
    return (int)length;
}

int net_recv(int id, void *data, uint32_t capacity) {
    if (!valid_socket(id)) return NET_ERR;
    if (sockets[id].type == NET_SOCK_STREAM && !sockets[id].rx_head &&
        sockets[id].state == NET_CLOSE_WAIT)
        return 0;
    return net_recv_common(id, data, capacity, 0, 0);
}

int net_recvfrom(int id, void *data, uint32_t capacity, uint32_t *ip,
                 uint16_t *port) {
    return net_recv_common(id, data, capacity, ip, port);
}

int net_shutdown(int id) {
    if (!valid_socket(id)) return NET_ERR;
    sockets[id].shut_read = 1;
    sockets[id].shut_write = 1;
    return NET_OK;
}

int net_close(int id) {
    net_socket_t *s;

    if (!valid_socket(id)) return NET_ERR;
    s = &sockets[id];
    /* A wire stream says goodbye; the loopback connection is torn down
     * locally like the rest of that test path. */
    if (s->type == NET_SOCK_STREAM && s->peer == INVALID_SOCKET &&
        (s->state == NET_ESTABLISHED || s->state == NET_CLOSE_WAIT))
        (void)tcp_emit(id, TCP_FLAG_FIN | TCP_FLAG_ACK, 0, 0);
    if (tcp_tx_id == id) tcp_tx_id = INVALID_SOCKET;
    while (s->rx_head) pkt_free(queue_pop(&s->rx_head, &s->rx_tail));
    s->used = 0;
    s->state = NET_CLOSED;
    return NET_OK;
}

uint32_t net_socket_state(int id) {
    return valid_socket(id) ? sockets[id].state : NET_CLOSED;
}

uint32_t net_socket_rx_pending(int id) {
    return valid_socket(id) ? (sockets[id].rx_head ? 1u : 0u) : 0u;
}

/* Driver poll hook: replay the one unacknowledged wire segment after the
 * retry interval. A driver that polls in a loop keeps a connection to an
 * unreachable peer bounded: after NET_TCP_RETRIES replays the socket fails
 * instead of waiting forever. */
void net_tcp_service(void) {
    net_socket_t *s;
    uint8_t mac[6];
    int iface;

    if (tcp_tx_id < 0) return;
    if (!valid_socket(tcp_tx_id)) {
        tcp_tx_id = INVALID_SOCKET;
        return;
    }
    if (tcp_tx_wait) {
        tcp_tx_wait--;
        if (tcp_tx_wait) return;
    }
    s = &sockets[tcp_tx_id];
    iface = net_iface_by_ip(s->local_ip);
    if (iface < 0) {
        tcp_tx_id = INVALID_SOCKET;
        return;
    }
    if (tcp_tx_retries >= NET_TCP_RETRIES) {
        tcp_tx_id = INVALID_SOCKET;
        s->state = NET_CLOSED;
        return;
    }
    tcp_tx_retries++;
    tcp_retransmits++;
    /* Re-resolve the next hop: the first SYN may have gone out before the
     * ARP reply arrived, and a stale zero MAC would be lost again. */
    if (net_arp_resolved(iface, s->remote_ip, mac))
        memcpy(tcp_tx_frame, mac, 6);
    stat_packets++;
    (void)interfaces[iface].transmit((uint32_t)iface, tcp_tx_frame,
                                     tcp_tx_length);
    tcp_tx_wait = NET_TCP_RETRY_POLLS;
}

uint32_t net_tcp_retransmits(void) { return tcp_retransmits; }

/* --------------------------------------------------------------- protocol */

static int tcp_emit(int id, uint32_t flags, const uint8_t *data,
                    uint32_t length) {
    net_socket_t *s;
    uint8_t frame[NET_PKT_SIZE];
    uint8_t *eth, *ipv4, *tcp, *payload;
    uint32_t total, iface;

    if (!valid_socket(id) || tx_depth >= 4u) {
        stat_dropped++;
        return NET_ERR;
    }
    s = &sockets[id];
    if (!s->remote_ip && !(flags & TCP_FLAG_SYN)) return NET_ERR;
    iface = net_iface_by_ip(s->local_ip ? s->local_ip : s->remote_ip);
    if (iface < 0) return NET_ERR;
    if (!s->local_ip) s->local_ip = interfaces[iface].ip;
    if (length > NET_PKT_SIZE - 54u) return NET_ERR;

    tx_depth++;
    memset(frame, 0, sizeof(frame));
    eth = frame;
    ipv4 = eth + 14;
    tcp = ipv4 + 20;
    payload = tcp + 20;
    if (length) memcpy(payload, data, length);
    total = 20u + 20u + length;

    frame_ethernet(frame, (int)iface, s->remote_ip);
    ipv4[0] = IPV4_VERSION_IHL;
    put16(ipv4 + 2, net_htons((uint16_t)total));
    ipv4[8] = IPV4_TTL;
    ipv4[9] = NET_IPPROTO_TCP;
    put32(ipv4 + 12, s->local_ip);
    put32(ipv4 + 16, s->remote_ip);
    put16(ipv4 + 10, net_htons(net_checksum(ipv4, 20)));
    put16(tcp, net_htons(s->local_port));
    put16(tcp + 2, net_htons(s->remote_port));
    put32_be(tcp + 4, s->seq);
    put32_be(tcp + 8, s->ack);
    tcp[12] = 0x50u;               /* five 32-bit words, no options */
    tcp[13] = (uint8_t)flags;
    put16(tcp + 14, net_htons(8192));
    put16(tcp + 16, 0);
    /* The pseudo-header names both endpoints, so the checksum is valid over
     * loopback and over a real link alike. */
    put16(tcp + 16,
          net_htons(tcp_checksum(s->local_ip, s->remote_ip, tcp,
                                 20u + length)));
    if (length) s->seq += length;
    if (flags & TCP_FLAG_SYN) s->seq++;
    stat_packets++;
    (void)interfaces[iface].transmit((uint32_t)iface, frame, 14u + length + 40u);
    tx_depth--;
    if (s->peer == INVALID_SOCKET && (length || (flags & TCP_FLAG_SYN))) {
        /* Keep the segment so net_tcp_service() can replay it. A pure ACK is
         * not cached: it acknowledges a peer segment and is not retransmitted
         * by this subset. */
        memcpy(tcp_tx_frame, frame, 14u + length + 40u);
        tcp_tx_length = 14u + length + 40u;
        tcp_tx_id = id;
        tcp_tx_wait = NET_TCP_RETRY_POLLS;
        tcp_tx_retries = 0;
    }
    return NET_OK;
}

static void tcp_input(int iface, const uint8_t *ipv4, const uint8_t *tcp,
                      uint32_t length) {
    net_socket_t *s;
    uint16_t sport = net_htons(get16(tcp));
    uint16_t dport = net_htons(get16(tcp + 2));
    uint32_t seq = get32_be(tcp + 4);
    uint32_t ack = get32_be(tcp + 8);
    uint32_t flags = tcp[13];
    uint32_t from_ip = get32(ipv4 + 12);
    uint32_t doff, data_length;
    int id;

    (void)iface;
    if (length < 20u) {
        stat_dropped++;
        return;
    }
    doff = (uint32_t)(tcp[12] >> 4) * 4u;
    if (doff < 20u || doff > length ||
        tcp_checksum(get32(ipv4 + 12), get32(ipv4 + 16), tcp, length) != 0) {
        stat_dropped++;
        return;
    }
    data_length = length - doff;
    id = find_stream(get32(ipv4 + 16), dport, from_ip, sport);
    if (id < 0) {
        stat_dropped++;
        return;
    }
    s = &sockets[id];

    /* connect() completes a loopback handshake synchronously, so that path
     * only routes data by port and tears the peer down locally. */
    if (s->peer != INVALID_SOCKET) {
        if (flags & TCP_FLAG_SYN) {
            stat_dropped++;
            return;
        }
        if (data_length &&
            (s->state == NET_ESTABLISHED || s->state == NET_CLOSE_WAIT))
            deliver_payload(id, from_ip, sport, tcp + doff, data_length);
        if (flags & TCP_FLAG_FIN) s->state = NET_CLOSE_WAIT;
        return;
    }

    if (flags & TCP_FLAG_RST) {
        s->state = NET_CLOSED;
        if (tcp_tx_id == id) tcp_tx_id = INVALID_SOCKET;
        return;
    }
    if (s->state == NET_SYN_SENT) {
        if ((flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) ==
                (TCP_FLAG_SYN | TCP_FLAG_ACK) && ack == s->seq) {
            s->ack = seq + 1u;
            s->state = NET_ESTABLISHED;
            if (tcp_tx_id == id) tcp_tx_id = INVALID_SOCKET;
            (void)tcp_emit(id, TCP_FLAG_ACK, 0, 0);
        } else {
            stat_dropped++;
        }
        return;
    }
    if ((flags & TCP_FLAG_ACK) && tcp_tx_id == id && ack == s->seq)
        tcp_tx_id = INVALID_SOCKET;
    if (data_length || (flags & TCP_FLAG_FIN)) {
        if (s->state != NET_ESTABLISHED && s->state != NET_CLOSE_WAIT) {
            stat_dropped++;
            return;
        }
        if (data_length)
            deliver_payload(id, from_ip, sport, tcp + doff, data_length);
        s->ack = seq + data_length + ((flags & TCP_FLAG_FIN) ? 1u : 0u);
        if (flags & TCP_FLAG_FIN) s->state = NET_CLOSE_WAIT;
        (void)tcp_emit(id, TCP_FLAG_ACK, 0, 0);
    }
}

static void udp_input(const uint8_t *ipv4, const uint8_t *udp,
                      uint32_t payload_length) {
    uint16_t dport = net_htons(get16(udp + 2));
    uint16_t sport = net_htons(get16(udp));
    int id = find_bound(get32(ipv4 + 16), dport, NET_SOCK_DGRAM);

    if (id < 0) {
        stat_dropped++;
        return;
    }
    deliver_payload(id, get32(ipv4 + 12), sport, udp + 8, payload_length);
}

static void icmp_input(int iface, const uint8_t *ipv4, const uint8_t *icmp,
                       uint32_t length) {
    uint8_t frame[NET_PKT_SIZE];
    uint8_t *reply_ip, *reply_icmp;
    uint32_t total;

    if (length < 8u) return;
    if (icmp[0] == ICMP_ECHO_REPLY) {
        echo_reply_seen = 1;          /* a ping from a real link came back */
        return;
    }
    if (icmp[0] != ICMP_ECHO_REQUEST) return;
    ping_reply_seen = 1;
    if (tx_depth >= 4u) return;
    memset(frame, 0, sizeof(frame));
    reply_ip = frame + 14;
    reply_icmp = reply_ip + 20;
    memcpy(reply_icmp, icmp, length);
    reply_icmp[0] = ICMP_ECHO_REPLY;
    put16(reply_icmp + 2, 0);
    put16(reply_icmp + 2, net_htons(net_checksum(reply_icmp, length)));
    total = 20u + length;
    frame_ethernet(frame, iface, get32(ipv4 + 12));
    reply_ip[0] = IPV4_VERSION_IHL;
    put16(reply_ip + 2, net_htons((uint16_t)total));
    reply_ip[8] = IPV4_TTL;
    reply_ip[9] = NET_IPPROTO_ICMP;
    put32(reply_ip + 12, get32(ipv4 + 16));
    put32(reply_ip + 16, get32(ipv4 + 12));
    put16(reply_ip + 10, net_htons(net_checksum(reply_ip, 20)));
    tx_depth++;
    stat_packets++;
    (void)interfaces[iface].transmit((uint32_t)iface, frame, 14u + total);
    tx_depth--;
}

int net_receive(int iface, const uint8_t *frame, uint32_t length) {
    const uint8_t *ipv4;
    uint32_t total, header_length, payload_length;

    net_init();
    if (iface < 0 || iface >= (int)NET_MAX_IFACES || !interfaces[iface].used)
        return NET_ERR;
    if (length < 14u) {
        stat_dropped++;
        return NET_ERR;
    }
    if (net_htons(get16(frame + 12)) == ETHERTYPE_ARP) {
        if (length >= 42u) arp_input(iface, frame + 14);
        else stat_dropped++;
        return NET_OK;
    }
    if (length < 34u || net_htons(get16(frame + 12)) != ETHERTYPE_IP) {
        stat_dropped++;
        return NET_ERR;
    }
    ipv4 = frame + 14;
    if ((ipv4[0] >> 4) != 4u || net_checksum(ipv4, 20) != 0) {
        stat_dropped++;
        return NET_ERR;
    }
    total = net_htons(get16(ipv4 + 2));
    header_length = (uint32_t)(ipv4[0] & 0x0Fu) * 4u;
    if (header_length < 20u || total < header_length ||
        14u + total > length) {
        stat_dropped++;
        return NET_ERR;
    }
    payload_length = total - header_length;
    switch (ipv4[9]) {
    case NET_IPPROTO_ICMP:
        icmp_input(iface, ipv4, ipv4 + header_length, payload_length);
        break;
    case NET_IPPROTO_UDP:
        if (payload_length >= 8u)
            udp_input(ipv4, ipv4 + header_length, payload_length - 8u);
        break;
    case NET_IPPROTO_TCP:
        if (payload_length >= 20u)
            tcp_input(iface, ipv4, ipv4 + header_length, payload_length);
        break;
    default:
        stat_dropped++;
        break;
    }
    return NET_OK;
}

/* -------------------------------------------------------------- self-test */

static int icmp_echo_loopback(void) {
    uint8_t frame[64];
    uint8_t *ipv4 = frame + 14;
    uint8_t *icmp = ipv4 + 20;
    uint32_t local = interfaces[0].ip;

    memset(frame, 0, sizeof(frame));
    icmp[0] = ICMP_ECHO_REQUEST;
    icmp[4] = 0x12;
    icmp[5] = 0x34;
    put16(icmp + 2, net_htons(net_checksum(icmp, 8)));
    put16(frame + 12, net_htons(ETHERTYPE_IP));
    ipv4[0] = IPV4_VERSION_IHL;
    put16(ipv4 + 2, net_htons(28));
    ipv4[8] = IPV4_TTL;
    ipv4[9] = NET_IPPROTO_ICMP;
    put32(ipv4 + 12, local);
    put32(ipv4 + 16, local);
    put16(ipv4 + 10, net_htons(net_checksum(ipv4, 20)));
    stat_packets++;
    if (interfaces[0].transmit(0, frame, 14u + 28u) != NET_OK) return 0;
    return ping_reply_seen ? 1 : 0;
}

int net_self_test(void) {
    int server, client, accepted;

    net_init();
    uint8_t request[12] = {'H', 'a', 'k', 'u', 'N', 'E', 'T', '!',
                           '1', '2', '3', '4'};
    uint8_t buffer[NET_PKT_SIZE];
    uint32_t loop = net_htonl(0x7F000001u);
    uint32_t from_ip = 0;
    uint16_t from_port = 0;
    int length;

    if (!icmp_echo_loopback()) return 0;
    if (!net_iface_count()) return 0;

    server = net_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
    client = net_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
    if (server < 0 || client < 0) return 0;
    if (net_bind(server, loop, net_htons(9000)) != NET_OK) return 0;
    if (net_listen(server, 2) != NET_OK) return 0;
    if (net_connect(client, loop, net_htons(9000)) != NET_OK) return 0;
    accepted = net_accept(server, &from_ip, &from_port);
    if (accepted < 0) return 0;
    if (net_socket_state(client) != NET_ESTABLISHED ||
        net_socket_state(accepted) != NET_ESTABLISHED)
        return 0;
    if (net_send(client, request, sizeof(request)) != NET_OK) return 0;
    length = net_recv(accepted, buffer, sizeof(buffer));
    if (length != (int)sizeof(request) || memcmp(buffer, request, length))
        return 0;

    net_close(client);
    net_close(accepted);
    net_close(server);

    server = net_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
    client = net_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
    if (server < 0 || client < 0) return 0;
    if (net_bind(server, loop, net_htons(9001)) != NET_OK) return 0;
    if (net_sendto(client, request, sizeof(request), loop,
                   net_htons(9001)) != NET_OK)
        return 0;
    length = net_recvfrom(server, buffer, sizeof(buffer), &from_ip, &from_port);
    if (length != (int)sizeof(request) || memcmp(buffer, request, length))
        return 0;
    net_close(client);
    net_close(server);
    return 1;
}
