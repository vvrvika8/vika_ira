/*
 * cluster_timer_raw-v4.c — высокоскоростной Raw Ethernet (AF_PACKET) узел
 * для детерминированного обмена, аппаратного CRC32 (SSE4.2) и in-memory
 * обработки полученных данных от всех узлов (< 100 мкс), с выводом в терминал
 * при превышении порога времени цикла (--warn-us, по умолчанию 200 мкс).
 *
 * Сборка:
 *   gcc -O3 -march=native -flto -Wall -Wextra -o cluster_timer_raw_3 cluster_timer_raw-v4.c -lm
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <ifaddrs.h>
#include <inttypes.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <math.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define CPU_RELAX() _mm_pause()
#elif defined(__aarch64__)
#define CPU_RELAX() __asm__ __volatile__("yield" ::: "memory")
#else
#define CPU_RELAX() do {} while (0)
#endif

#define WIRE_TAG          0x43544D52U
#define WIRE_REV          3U
#define ETHERTYPE_DEFAULT 0x88B5U

#define MSG_HELLO         0x10U
#define MSG_BLOCK         0x20U
#define MSG_ATTEST        0x30U

#define PEER_MIN          2U
#define PEER_MAX          32U
#define ETH_HDR_LEN       14U
#define MTU_MIN           512U
#define MTU_MAX           9000U
#define FRAG_SLOT_MAX     600U
#define BLOCK_BYTE_MIN    16U

#define MAC_DEFAULT       "03:54:4d:52:00:01"
#define PEERS_DEFAULT     3U
#define BLOCK_DEFAULT     2048U
#define RUN_DEFAULT       300U
#define SKIP_DEFAULT      1000U
#define WAIT_DEFAULT_US   50000U
#define RETRY_DEFAULT     2U
#define PRIO_DEFAULT      90U
#define BUSY_US_DEFAULT   50U
#define WARN_DEFAULT_US   200U  /* порог вывода в терминал, мкс */

#define WAIT_MIN_US       200U
#define WAIT_MAX_US       5000000U
#define RETRY_MAX         50U
#define RUN_MAX_S         7200U
#define SKIP_MAX          500000U

#define SYNC_PING_MS      25
#define SYNC_QUIET_MS     80
#define SYNC_DEADLINE_S   12
#define ATTEST_PING_MS    40
#define ATTEST_DEADLINE_S 4

#define SO_RCVBUF_BYTES   (16U * 1024U * 1024U)
#define SO_SNDBUF_BYTES   (16U * 1024U * 1024U)
#define CSV_STREAM_BYTES  (1U * 1024U * 1024U)
#define RX_BATCH          32U
#define RX_FRAME_CAP      (ETH_HDR_LEN + MTU_MAX + 64U)

#pragma pack(push, 1)
typedef struct {
    uint32_t tag;
    uint16_t rev;
    uint16_t kind;
    uint64_t phase;
    uint32_t origin;
    uint32_t piece_no;
    uint32_t piece_of;
    uint32_t block_len;
    uint32_t piece_len;
    uint32_t checksum;
    uint64_t stamp;
} msg_head_t;

typedef struct {
    uint8_t    dst_mac[6];
    uint8_t    src_mac[6];
    uint16_t   ethertype;
    msg_head_t msg;
} raw_head_t;
#pragma pack(pop)

_Static_assert(sizeof(msg_head_t) == 48, "msg_head_t must be 48 bytes");
_Static_assert(sizeof(raw_head_t) == 62, "raw_head_t must be 62 bytes");

typedef struct {
    uint32_t id, peers;
    char     iface[64];
    char     dst_mac_str[32];
    uint8_t  dst_mac[6];
    uint16_t ethertype;
    uint32_t mtu_override;
    uint32_t block, run_s, skip, wait_us, retry;
    int32_t  cpu;
    uint32_t prio;
    uint32_t busy_us;
    uint32_t max_rows;
    uint32_t warn_us;
    bool     no_crc;
    bool     no_qdisc_bypass;
    bool     lock_cstates;
    char     csv_path[256];
} opts_t;

typedef struct {
    int                fd;
    int                ifindex;
    char               ifname[IFNAMSIZ];
    uint8_t            src_mac[6];
    uint8_t            dst_mac[6];
    uint16_t           ethertype;
    uint32_t           mtu;
    uint32_t           frag_cap;
    struct sockaddr_ll dst_ll;
} raw_chan_t;

typedef enum {
    CYCLE_READY = 0, CYCLE_TIMEOUT = 1, CYCLE_FORWARD = 2, CYCLE_STOPPED = 3
} cycle_rc_t;

typedef struct {
    cycle_rc_t rc;
    uint32_t   peer_ok;
    uint64_t   jump_to;
    uint64_t   peer_stamp[PEER_MAX];
    bool       peer_got[PEER_MAX];
    double     blocked_us;
    double     first_peer_us;
    uint64_t   rx_digest;
} cycle_out_t;

typedef struct {
    double   *values;
    size_t    size, cap;
    uint64_t  total_seen;
    uint64_t  under100, over100;
    uint64_t  under150, fast, slow, bands[16];
    double    first_peer_sum;
    double    wait_all_sum;
} metrics_t;

typedef struct {
    uint64_t phase;
    float    prep_us;
    float    tx_us;
    float    cycle_us;
    float    wait_us;
    float    merge_us;
    float    rtt_first_us;
    uint16_t peers;
    uint16_t retry;
    int32_t  rc;
} csv_row_t;

typedef struct {
    raw_head_t        *heads;
    struct iovec     (*iov)[2];
    struct mmsghdr    *msgs;
    struct sockaddr_ll dst_ll;
    uint32_t           pieces;
} tx_ctx_t;

typedef struct {
    uint8_t        bufs[RX_BATCH][RX_FRAME_CAP];
    struct iovec   iov[RX_BATCH];
    struct mmsghdr msgs[RX_BATCH];
    int            cur;
    int            cnt;
} rx_ctx_t;

static const double BAND_EDGES[15] = {
    10.0, 20.0, 30.0, 40.0, 50.0, 60.0, 70.0, 80.0,
    90.0, 100.0, 125.0, 150.0, 200.0, 500.0, 2000.0
};

static volatile sig_atomic_t g_halt = 0;
static void catch_signal(int s) { (void)s; g_halt = 1; }

static inline uint64_t mono_ns(void) {
    struct timespec t;
#ifdef CLOCK_MONOTONIC_RAW
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &t) == 0)
        return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
#endif
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static inline uint64_t be64_pack(uint64_t v) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return ((uint64_t)htonl((uint32_t)(v & 0xFFFFFFFFULL)) << 32) |
           (uint64_t)htonl((uint32_t)(v >> 32));
#else
    return v;
#endif
}
static inline uint64_t be64_unpack(uint64_t v) { return be64_pack(v); }

/* Программная таблица CRC32C (Castagnoli, полином 0x82F63B78) для совместимости с SSE4.2 */
static uint32_t crc32c_table[256];
static int crc_ready = 0;

static void crc_setup(void) {
    if (crc_ready) return;
    for (uint32_t i = 0; i < 256U; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) {
            c = (c & 1U) ? (0x82F63B78U ^ (c >> 1)) : (c >> 1);
        }
        crc32c_table[i] = c;
    }
    crc_ready = 1;
}

/* Аппаратный SSE4.2 CRC32C с автоматическим фолбэком на табличный расчёт */
static inline uint32_t crc_of(const uint8_t *buf, size_t len) {
    uint32_t c = 0xFFFFFFFFU;
    size_t i = 0;

#if defined(__x86_64__) && defined(__SSE4_2__)
    for (; i + 8U <= len; i += 8U) {
        uint64_t val;
        memcpy(&val, buf + i, sizeof(val));
        c = (uint32_t)_mm_crc32_u64((uint64_t)c, val);
    }
    for (; i < len; i++) {
        c = _mm_crc32_u8(c, buf[i]);
    }
#elif defined(__i386__) && defined(__SSE4_2__)
    for (; i + 4U <= len; i += 4U) {
        uint32_t val;
        memcpy(&val, buf + i, sizeof(val));
        c = _mm_crc32_u32(c, val);
    }
    for (; i < len; i++) {
        c = _mm_crc32_u8(c, buf[i]);
    }
#else
    for (; i < len; i++) {
        c = crc32c_table[(c ^ buf[i]) & 0xFFU] ^ (c >> 8);
    }
#endif
    return c ^ 0xFFFFFFFFU;
}

static int num_in_range(const char *s, uint32_t lo, uint32_t hi, uint32_t *out) {
    if (!s || !*s) return -1;
    if (*s == '-' || *s == '+' || isspace((unsigned char)*s)) return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno == ERANGE || end == s || *end != '\0') return -1;
    if (v < (unsigned long long)lo || v > (unsigned long long)hi) return -1;
    *out = (uint32_t)v;
    return 0;
}

static int parse_mac(const char *s, uint8_t mac[6]) {
    unsigned int b[6];
    char trail = 0;
    if (!s || sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x%c",
                     &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &trail) != 6)
        return -1;
    for (int i = 0; i < 6; i++) {
        if (b[i] > 0xFFU) return -1;
        mac[i] = (uint8_t)b[i];
    }
    return 0;
}

static bool is_broadcast_mac(const uint8_t mac[6]) {
    for (int i = 0; i < 6; i++) if (mac[i] != 0xFFU) return false;
    return true;
}

static void opts_defaults(opts_t *o) {
    memset(o, 0, sizeof(*o));
    o->id = 0;
    o->peers = PEERS_DEFAULT;
    snprintf(o->dst_mac_str, sizeof(o->dst_mac_str), "%s", MAC_DEFAULT);
    (void)parse_mac(MAC_DEFAULT, o->dst_mac);
    o->ethertype = ETHERTYPE_DEFAULT;
    o->block = BLOCK_DEFAULT;
    o->run_s = RUN_DEFAULT;
    o->skip = SKIP_DEFAULT;
    o->wait_us = WAIT_DEFAULT_US;
    o->retry = RETRY_DEFAULT;
    o->cpu = -1;
    o->prio = PRIO_DEFAULT;
    o->busy_us = BUSY_US_DEFAULT;
    o->warn_us = WARN_DEFAULT_US;
    o->no_crc = false; /* Аппаратный SSE4.2 CRC32C включён по умолчанию */
    o->lock_cstates = true;
}

static void usage(const char *p) {
    printf(
        "Использование: sudo %s --iface NAME|IP [ОПЦИИ]\n\n"
        "  --id N             Идентификатор узла (0..peers-1, по умолчанию 0)\n"
        "  --peers N          Всего узлов (2..%u, по умолчанию %u)\n"
        "  --iface NAME|IP    Ethernet-интерфейс или IPv4 (обязательно)\n"
        "  --mac AA:BB:...    MAC назначения (по умолчанию %s)\n"
        "  --ethertype HEX    EtherType (по умолчанию 0x%04X)\n"
        "  --mtu BYTES        Принудительный MTU (%u..%u, 0=авто)\n"
        "  --block BYTES      Размер блока (по умолчанию %u)\n"
        "  --run SEC          Длительность замеров, с (по умолчанию %u с)\n"
        "  --skip N           Пропустить N первых циклов (по умолчанию %u)\n"
        "  --wait-us US       Таймаут на цикл, мкс (по умолчанию %u)\n"
        "  --retry N          Повторов (по умолчанию %u)\n"
        "  --cpu N            Закрепить процесс на ядре CPU N\n"
        "  --prio N           Приоритет SCHED_FIFO (0=выкл., 1..99, по умолчанию %u)\n"
        "  --busy-us US       SO_BUSY_POLL в мкс (0=выкл., по умолчанию %u)\n"
        "  --max-rows N       Лимит записей в RAM\n"
        "  --warn-us US       Печатать в терминал циклы дольше US мкс (по умолчанию %u, 0=выкл.)\n"
        "  --no-crc           Отключить CRC32C\n"
        "  --crc              Включить аппаратный SSE4.2 CRC32C (по умолчанию вкл.)\n"
        "  --no-qdisc-bypass  Не включать PACKET_QDISC_BYPASS\n"
        "  --lock-cstates     Заблокировать сон CPU (/dev/cpu_dma_latency=0)\n"
        "  --allow-cstates    Не блокировать сон CPU\n"
        "  --csv FILE         Записать журнал циклов в CSV после теста\n"
        "  --help             Справка\n",
        p, PEER_MAX, PEERS_DEFAULT, MAC_DEFAULT, ETHERTYPE_DEFAULT,
        MTU_MIN, MTU_MAX, BLOCK_DEFAULT, RUN_DEFAULT,
        SKIP_DEFAULT, WAIT_DEFAULT_US, RETRY_DEFAULT,
        PRIO_DEFAULT, BUSY_US_DEFAULT, WARN_DEFAULT_US);
}

static int parse_cli(int argc, char **argv, opts_t *o, bool *help_only) {
    enum {
        O_ID = 1000, O_PEERS, O_IFACE, O_MAC, O_ETHERTYPE, O_MTU,
        O_BLOCK, O_RUN, O_SKIP, O_WAIT, O_RETRY, O_CPU, O_PRIO,
        O_BUSY, O_MAX_ROWS, O_WARN_US, O_NO_CRC, O_CRC, O_NO_QDISC, O_LOCK_CSTATES,
        O_ALLOW_CSTATES, O_CSV, O_HELP
    };
    static const struct option lopts[] = {
        {"id",              required_argument, NULL, O_ID},
        {"peers",           required_argument, NULL, O_PEERS},
        {"iface",           required_argument, NULL, O_IFACE},
        {"mac",             required_argument, NULL, O_MAC},
        {"ethertype",       required_argument, NULL, O_ETHERTYPE},
        {"mtu",             required_argument, NULL, O_MTU},
        {"block",           required_argument, NULL, O_BLOCK},
        {"run",             required_argument, NULL, O_RUN},
        {"skip",            required_argument, NULL, O_SKIP},
        {"wait-us",         required_argument, NULL, O_WAIT},
        {"retry",           required_argument, NULL, O_RETRY},
        {"cpu",             required_argument, NULL, O_CPU},
        {"prio",            required_argument, NULL, O_PRIO},
        {"busy-us",         required_argument, NULL, O_BUSY},
        {"max-rows",        required_argument, NULL, O_MAX_ROWS},
        {"warn-us",         required_argument, NULL, O_WARN_US},
        {"no-crc",          no_argument,       NULL, O_NO_CRC},
        {"crc",             no_argument,       NULL, O_CRC},
        {"no-qdisc-bypass", no_argument,       NULL, O_NO_QDISC},
        {"lock-cstates",    no_argument,       NULL, O_LOCK_CSTATES},
        {"allow-cstates",   no_argument,       NULL, O_ALLOW_CSTATES},
        {"csv",             required_argument, NULL, O_CSV},
        {"help",            no_argument,       NULL, O_HELP},
        {NULL, 0, NULL, 0}
    };
    uint32_t u = 0;
    int c;
    while ((c = getopt_long(argc, argv, "h", lopts, NULL)) != -1) {
        switch (c) {
        case O_ID:            if (num_in_range(optarg, 0, PEER_MAX - 1U, &u)) return -1; o->id = u; break;
        case O_PEERS:         if (num_in_range(optarg, PEER_MIN, PEER_MAX, &u)) return -1; o->peers = u; break;
        case O_IFACE:         if (strlen(optarg) >= sizeof(o->iface)) return -1; snprintf(o->iface, sizeof(o->iface), "%s", optarg); break;
        case O_MAC:           if (parse_mac(optarg, o->dst_mac) != 0) return -1; snprintf(o->dst_mac_str, sizeof(o->dst_mac_str), "%s", optarg); break;
        case O_ETHERTYPE:     if (num_in_range(optarg, 0x0600, 0xFFFF, &u)) return -1; o->ethertype = (uint16_t)u; break;
        case O_MTU:           if (num_in_range(optarg, MTU_MIN, MTU_MAX, &u)) return -1; o->mtu_override = u; break;
        case O_BLOCK:         if (num_in_range(optarg, BLOCK_BYTE_MIN, MTU_MAX * FRAG_SLOT_MAX, &u)) return -1; o->block = u; break;
        case O_RUN:           if (num_in_range(optarg, 1, RUN_MAX_S, &u)) return -1; o->run_s = u; break;
        case O_SKIP:          if (num_in_range(optarg, 0, SKIP_MAX, &u)) return -1; o->skip = u; break;
        case O_WAIT:          if (num_in_range(optarg, WAIT_MIN_US, WAIT_MAX_US, &u)) return -1; o->wait_us = u; break;
        case O_RETRY:         if (num_in_range(optarg, 0, RETRY_MAX, &u)) return -1; o->retry = u; break;
        case O_CPU:           if (num_in_range(optarg, 0, 1023, &u)) return -1; o->cpu = (int32_t)u; break;
        case O_PRIO:          if (num_in_range(optarg, 0, 99, &u)) return -1; o->prio = u; break;
        case O_BUSY:          if (num_in_range(optarg, 0, 5000, &u)) return -1; o->busy_us = u; break;
        case O_MAX_ROWS:      if (num_in_range(optarg, 0, 50000000U, &u)) return -1; o->max_rows = u; break;
        case O_WARN_US:       if (num_in_range(optarg, 0, 5000000U, &u)) return -1; o->warn_us = u; break;
        case O_NO_CRC:        o->no_crc = true; break;
        case O_CRC:           o->no_crc = false; break;
        case O_NO_QDISC:      o->no_qdisc_bypass = true; break;
        case O_LOCK_CSTATES:  o->lock_cstates = true; break;
        case O_ALLOW_CSTATES: o->lock_cstates = false; break;
        case O_CSV:           if (strlen(optarg) >= sizeof(o->csv_path)) return -1; snprintf(o->csv_path, sizeof(o->csv_path), "%s", optarg); break;
        case O_HELP:
        case 'h':             *help_only = true; return 0;
        default:              return -1;
        }
    }
    return optind < argc ? -1 : 0;
}

static int resolve_ifname(const char *spec, char out_name[IFNAMSIZ]) {
    if (!spec || !*spec) return -1;
    struct in_addr want_ip;
    if (inet_pton(AF_INET, spec, &want_ip) != 1) {
        if (strlen(spec) >= IFNAMSIZ) return -1;
        snprintf(out_name, IFNAMSIZ, "%s", spec);
        return 0;
    }
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0) return -1;
    int found = -1;
    for (struct ifaddrs *it = list; it != NULL; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        const struct sockaddr_in *sin = (const struct sockaddr_in *)it->ifa_addr;
        if (sin->sin_addr.s_addr == want_ip.s_addr) {
            snprintf(out_name, IFNAMSIZ, "%s", it->ifa_name);
            found = 0; break;
        }
    }
    freeifaddrs(list);
    return found;
}

static void prefault_stack(void) {
    volatile uint8_t dummy[131072];
    for (size_t i = 0; i < sizeof(dummy); i += 4096U) dummy[i] = 0;
}

static int lock_cpu_dma_latency(void) {
    int fd = open("/dev/cpu_dma_latency", O_WRONLY);
    if (fd < 0) return -1;
    int32_t target_us = 0;
    if (write(fd, &target_us, sizeof(target_us)) != (ssize_t)sizeof(target_us)) {
        close(fd); return -1;
    }
    return fd;
}

static void apply_realtime_tuning(const opts_t *o) {
    (void)mlockall(MCL_CURRENT | MCL_FUTURE);
    prefault_stack();
    if (o->cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET((size_t)o->cpu, &set);
        (void)sched_setaffinity(0, sizeof(set), &set);
    }
    if (o->prio > 0U) {
        struct sched_param sp;
        memset(&sp, 0, sizeof(sp));
        sp.sched_priority = (int)o->prio;
        (void)sched_setscheduler(0, SCHED_FIFO, &sp);
    }
}

static int init_raw_channel(const opts_t *o, raw_chan_t *ch) {
    memset(ch, 0, sizeof(*ch));
    ch->fd = -1;
    ch->ethertype = o->ethertype;
    memcpy(ch->dst_mac, o->dst_mac, 6);
    if (resolve_ifname(o->iface, ch->ifname) != 0) return -1;

    int fd = socket(AF_PACKET, SOCK_RAW, htons(o->ethertype));
    if (fd < 0) { perror("socket(AF_PACKET)"); return -1; }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ch->ifname);
    if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) { close(fd); return -1; }
    ch->ifindex = ifr.ifr_ifindex;
    if (ioctl(fd, SIOCGIFHWADDR, &ifr) < 0) { close(fd); return -1; }
    memcpy(ch->src_mac, ifr.ifr_hwaddr.sa_data, 6);
    if (ioctl(fd, SIOCGIFMTU, &ifr) < 0) { close(fd); return -1; }

    uint32_t nic_mtu = (uint32_t)ifr.ifr_mtu;
    uint32_t eff_mtu = o->mtu_override ? o->mtu_override : nic_mtu;
    if (eff_mtu > nic_mtu) eff_mtu = nic_mtu;
    if (eff_mtu < MTU_MIN) eff_mtu = MTU_MIN;
    if (eff_mtu > MTU_MAX) eff_mtu = MTU_MAX;
    ch->mtu = eff_mtu;
    ch->frag_cap = eff_mtu - (uint32_t)sizeof(msg_head_t);

    int buf = (int)SO_RCVBUF_BYTES;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
    buf = (int)SO_SNDBUF_BYTES;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
    int prio = 6;
    setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &prio, sizeof(prio));

#ifdef PACKET_QDISC_BYPASS
    if (!o->no_qdisc_bypass) {
        int on = 1;
        (void)setsockopt(fd, SOL_PACKET, PACKET_QDISC_BYPASS, &on, sizeof(on));
    }
#endif
#ifdef PACKET_IGNORE_OUTGOING
    { int on = 1; (void)setsockopt(fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &on, sizeof(on)); }
#endif
#ifdef SO_BUSY_POLL
    if (o->busy_us > 0U) {
        int bu = (int)o->busy_us;
        (void)setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL, &bu, sizeof(bu));
#ifdef SO_PREFER_BUSY_POLL
        int pref = 1; (void)setsockopt(fd, SOL_SOCKET, SO_PREFER_BUSY_POLL, &pref, sizeof(pref));
#endif
#ifdef SO_BUSY_POLL_BUDGET
        int budget = 64; (void)setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL_BUDGET, &budget, sizeof(budget));
#endif
    }
#endif

    struct sockaddr_ll bind_ll;
    memset(&bind_ll, 0, sizeof(bind_ll));
    bind_ll.sll_family = AF_PACKET;
    bind_ll.sll_protocol = htons(o->ethertype);
    bind_ll.sll_ifindex = ch->ifindex;
    if (bind(fd, (struct sockaddr *)&bind_ll, sizeof(bind_ll)) < 0) { close(fd); return -1; }

    if ((ch->dst_mac[0] & 1U) && !is_broadcast_mac(ch->dst_mac)) {
        struct packet_mreq mreq;
        memset(&mreq, 0, sizeof(mreq));
        mreq.mr_ifindex = ch->ifindex;
        mreq.mr_type = PACKET_MR_MULTICAST;
        mreq.mr_alen = 6;
        memcpy(mreq.mr_address, ch->dst_mac, 6);
        if (setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
            close(fd); return -1;
        }
    }

    memset(&ch->dst_ll, 0, sizeof(ch->dst_ll));
    ch->dst_ll.sll_family = AF_PACKET;
    ch->dst_ll.sll_protocol = htons(o->ethertype);
    ch->dst_ll.sll_ifindex = ch->ifindex;
    ch->dst_ll.sll_halen = 6;
    memcpy(ch->dst_ll.sll_addr, ch->dst_mac, 6);
    ch->fd = fd;
    return 0;
}

static void raw_head_pack(raw_head_t *rh, const raw_chan_t *ch,
                          uint16_t kind, uint64_t phase,
                          uint32_t origin, uint32_t pno, uint32_t pof,
                          uint32_t blen, uint32_t plen, uint32_t crc, uint64_t stamp) {
    memcpy(rh->dst_mac, ch->dst_mac, 6);
    memcpy(rh->src_mac, ch->src_mac, 6);
    rh->ethertype = htons(ch->ethertype);
    rh->msg.tag = htonl(WIRE_TAG);
    rh->msg.rev = htons(WIRE_REV);
    rh->msg.kind = htons(kind);
    rh->msg.phase = be64_pack(phase);
    rh->msg.origin = htonl(origin);
    rh->msg.piece_no = htonl(pno);
    rh->msg.piece_of = htonl(pof);
    rh->msg.block_len = htonl(blen);
    rh->msg.piece_len = htonl(plen);
    rh->msg.checksum = htonl(crc);
    rh->msg.stamp = be64_pack(stamp);
}

static inline int raw_head_unpack(const uint8_t *frame, size_t n,
                                  const raw_chan_t *ch, msg_head_t *out) {
    if (__builtin_expect(n < sizeof(raw_head_t), 0)) return 0;
    const raw_head_t *rh = (const raw_head_t *)frame;
    if (__builtin_expect(ntohs(rh->ethertype) != ch->ethertype, 0)) return 0;
    if (__builtin_expect(memcmp(rh->src_mac, ch->src_mac, 6) == 0, 0)) return 0;
    out->tag = ntohl(rh->msg.tag);
    out->rev = ntohs(rh->msg.rev);
    out->kind = ntohs(rh->msg.kind);
    if (__builtin_expect(out->tag != WIRE_TAG || out->rev != WIRE_REV, 0)) return 0;
    out->phase = be64_unpack(rh->msg.phase);
    out->origin = ntohl(rh->msg.origin);
    out->piece_no = ntohl(rh->msg.piece_no);
    out->piece_of = ntohl(rh->msg.piece_of);
    out->block_len = ntohl(rh->msg.block_len);
    out->piece_len = ntohl(rh->msg.piece_len);
    out->checksum = ntohl(rh->msg.checksum);
    out->stamp = be64_unpack(rh->msg.stamp);
    return __builtin_expect(sizeof(raw_head_t) + out->piece_len <= n, 1) ? 1 : 0;
}

static int post_hello(const raw_chan_t *ch, const opts_t *o) {
    raw_head_t rh;
    raw_head_pack(&rh, ch, MSG_HELLO, 0, o->id, 0, 1, 0, 0, 0, 0);
    return sendto(ch->fd, &rh, sizeof(rh), 0,
                  (const struct sockaddr *)&ch->dst_ll, sizeof(ch->dst_ll)) == (ssize_t)sizeof(rh) ? 0 : -1;
}

static int post_attest(const raw_chan_t *ch, const opts_t *o, uint64_t phase, uint64_t stamp) {
    raw_head_t rh;
    raw_head_pack(&rh, ch, MSG_ATTEST, phase, o->id, 0, 1, 0, 0, 0, stamp);
    return sendto(ch->fd, &rh, sizeof(rh), 0,
                  (const struct sockaddr *)&ch->dst_ll, sizeof(ch->dst_ll)) == (ssize_t)sizeof(rh) ? 0 : -1;
}

static inline void embed_stamp(uint8_t *b, uint64_t s) {
    uint64_t n = be64_pack(s);
    memcpy(b, &n, sizeof(n));
}

/* Векторизуемая in-memory обработка исходящего блока (п. 4.1 ТЗ) */
static inline void process_tx_block_in_memory(uint8_t * restrict buf, uint32_t len, uint64_t phase) {
    uint8_t mask = (uint8_t)((phase & 0xFFU) ^ 0x5AU);
    for (uint32_t i = 8U; i < len; i++) {
        buf[i] ^= mask;
    }
}

/*
 * In-memory обработка полученных пакетов от всех удалённых узлов (п. 4.1 ТЗ):
 * копирует и преобразует полезную нагрузку фрагмента от пира pid в рабочем
 * ОЗУ-буфере узла и вычисляет 64-битную сводку (digest) для верификации.
 */
static inline uint64_t process_rx_payload_in_memory(
    uint8_t * restrict peer_workspace,
    const uint8_t * restrict rx_payload,
    uint32_t offset,
    uint32_t len,
    uint64_t phase)
{
    uint8_t * restrict dst = peer_workspace + offset;
    const uint8_t mask = (uint8_t)((phase & 0xFFU) ^ 0xA5U);
    uint64_t acc = 0x9E3779B97F4A7C15ULL ^ phase;

    uint32_t i = 0;
    const uint64_t mask64 = (uint64_t)mask * 0x0101010101010101ULL;
    for (; i + 8U <= len; i += 8U) {
        uint64_t w;
        memcpy(&w, rx_payload + i, sizeof(w));
        w ^= mask64;
        memcpy(dst + i, &w, sizeof(w));
        acc ^= w;
    }
    for (; i < len; i++) {
        uint8_t b = rx_payload[i] ^ mask;
        dst[i] = b;
        acc ^= ((uint64_t)b << ((i & 7U) * 8U));
    }
    return acc;
}

static int tx_ctx_init(tx_ctx_t *tx, const raw_chan_t *ch, const opts_t *o,
                       uint8_t *block, const uint32_t *piece_crcs, uint32_t pieces) {
    memset(tx, 0, sizeof(*tx));
    tx->pieces = pieces;
    tx->dst_ll = ch->dst_ll;
    tx->heads = (raw_head_t *)calloc(pieces, sizeof(raw_head_t));
    tx->iov = calloc(pieces, sizeof(*tx->iov));
    tx->msgs = (struct mmsghdr *)calloc(pieces, sizeof(struct mmsghdr));
    if (!tx->heads || !tx->iov || !tx->msgs) {
        free(tx->heads); free(tx->iov); free(tx->msgs);
        return -1;
    }
    for (uint32_t pi = 0; pi < pieces; pi++) {
        uint32_t off = pi * ch->frag_cap;
        uint32_t plen = o->block - off;
        if (plen > ch->frag_cap) plen = ch->frag_cap;
        raw_head_pack(&tx->heads[pi], ch, MSG_BLOCK, 0, o->id, pi, pieces,
                      o->block, plen, piece_crcs[pi], 0);
        tx->iov[pi][0].iov_base = &tx->heads[pi];
        tx->iov[pi][0].iov_len = sizeof(raw_head_t);
        tx->iov[pi][1].iov_base = block + off;
        tx->iov[pi][1].iov_len = plen;
        tx->msgs[pi].msg_hdr.msg_name = &tx->dst_ll;
        tx->msgs[pi].msg_hdr.msg_namelen = sizeof(tx->dst_ll);
        tx->msgs[pi].msg_hdr.msg_iov = tx->iov[pi];
        tx->msgs[pi].msg_hdr.msg_iovlen = 2;
    }
    return 0;
}

static void tx_ctx_free(tx_ctx_t *tx) {
    free(tx->heads); free(tx->iov); free(tx->msgs);
}

static int post_block_mmsg(int fd, tx_ctx_t *tx, uint64_t phase, uint64_t stamp,
                           const uint32_t *piece_crcs, double *tx_us_out) {
    uint64_t t0 = mono_ns();
    uint64_t phase_be = be64_pack(phase);
    uint64_t stamp_be = be64_pack(stamp);
    for (uint32_t pi = 0; pi < tx->pieces; pi++) {
        tx->heads[pi].msg.phase = phase_be;
        tx->heads[pi].msg.stamp = stamp_be;
        tx->heads[pi].msg.checksum = htonl(piece_crcs[pi]);
    }
    uint32_t sent = 0;
    while (sent < tx->pieces) {
        int r = sendmmsg(fd, tx->msgs + sent, tx->pieces - sent, 0);
        if (__builtin_expect(r < 0, 0)) { if (errno == EINTR) continue; return -1; }
        if (__builtin_expect(r == 0, 0)) return -1;
        sent += (uint32_t)r;
    }
    if (tx_us_out) *tx_us_out = (double)(mono_ns() - t0) / 1000.0;
    return 0;
}

static rx_ctx_t *rx_ctx_create(void) {
    rx_ctx_t *rx = (rx_ctx_t *)calloc(1, sizeof(rx_ctx_t));
    if (!rx) return NULL;
    for (uint32_t i = 0; i < RX_BATCH; i++) {
        rx->iov[i].iov_base = rx->bufs[i];
        rx->iov[i].iov_len = sizeof(rx->bufs[i]);
        rx->msgs[i].msg_hdr.msg_iov = &rx->iov[i];
        rx->msgs[i].msg_hdr.msg_iovlen = 1;
    }
    return rx;
}

static cycle_out_t wait_round(const raw_chan_t *ch, rx_ctx_t *rx,
                              uint8_t *peer_rx_pool, size_t block_stride,
                              const opts_t *o, uint64_t target_phase,
                              uint32_t expect_pieces) {
    cycle_out_t out;
    memset(&out, 0, sizeof(out));
    out.rc = CYCLE_TIMEOUT;
    bool first_peer_logged = false;
    uint8_t got_bits[PEER_MAX][(FRAG_SLOT_MAX + 7U) / 8U];
    uint32_t got_cnt[PEER_MAX];
    memset(got_bits, 0, sizeof(got_bits));
    memset(got_cnt, 0, sizeof(got_cnt));

    const uint32_t peer_total = o->peers - 1U;
    uint64_t t_start = mono_ns();
    uint64_t deadline = t_start + (uint64_t)o->wait_us * 1000ULL;

    while (!g_halt) {
        if (rx->cur >= rx->cnt) {
            int nmsgs = recvmmsg(ch->fd, rx->msgs, RX_BATCH, MSG_DONTWAIT, NULL);
            if (nmsgs < 0) {
                if (__builtin_expect(errno == EAGAIN || errno == EWOULDBLOCK, 1)) {
                    uint64_t now_ns = mono_ns();
                    if (__builtin_expect(now_ns >= deadline, 0)) break;
                    CPU_RELAX();
                    continue;
                }
                if (errno == EINTR) { if (g_halt) { out.rc = CYCLE_STOPPED; break; } continue; }
                break;
            }
            if (nmsgs == 0) { CPU_RELAX(); continue; }
            rx->cur = 0;
            rx->cnt = nmsgs;
        }
        int m = rx->cur++;
        msg_head_t h;
        if (!raw_head_unpack(rx->bufs[m], rx->msgs[m].msg_len, ch, &h)) continue;
        if (h.kind != MSG_BLOCK || h.origin >= o->peers || h.origin == o->id) continue;
        if (h.phase > target_phase) {
            rx->cur--; out.rc = CYCLE_FORWARD; out.jump_to = h.phase; break;
        }
        if (h.phase < target_phase) continue;
        if (h.piece_of != expect_pieces || h.piece_no >= expect_pieces || h.block_len != o->block) continue;

        const uint8_t *payload = rx->bufs[m] + sizeof(raw_head_t);
        if (!o->no_crc && crc_of(payload, h.piece_len) != h.checksum) continue;

        uint32_t pid = h.origin;
        uint32_t bi = h.piece_no / 8U;
        uint8_t bit = (uint8_t)(1U << (h.piece_no % 8U));
        if ((got_bits[pid][bi] & bit) == 0U) {
            got_bits[pid][bi] |= bit;
            got_cnt[pid]++;
            if (h.piece_no == 0U) out.peer_stamp[pid] = h.stamp;

            /* In-memory обработка полученного фрагмента от узла pid */
            uint32_t off = h.piece_no * ch->frag_cap;
            if (off + h.piece_len <= o->block) {
                out.rx_digest ^= process_rx_payload_in_memory(
                    peer_rx_pool + (size_t)pid * block_stride,
                    payload, off, h.piece_len, target_phase);
            }

            if (got_cnt[pid] == expect_pieces && !out.peer_got[pid]) {
                out.peer_got[pid] = true;
                out.peer_ok++;
                if (!first_peer_logged) {
                    out.first_peer_us = (double)(mono_ns() - t_start) / 1000.0;
                    first_peer_logged = true;
                }
            }
        }
        if (out.peer_ok == peer_total) { out.rc = CYCLE_READY; break; }
    }
    if (g_halt && out.rc != CYCLE_READY) out.rc = CYCLE_STOPPED;
    out.blocked_us = (double)(mono_ns() - t_start) / 1000.0;
    return out;
}

static int sync_peers(const raw_chan_t *ch, const opts_t *o) {
    bool seen[PEER_MAX];
    memset(seen, 0, sizeof(seen));
    seen[o->id] = true;
    uint32_t seen_n = 1U;
    uint64_t deadline = mono_ns() + (uint64_t)SYNC_DEADLINE_S * 1000000000ULL;
    uint64_t last_post = 0, all_at = 0;
    uint8_t rx[256];

    while (!g_halt) {
        uint64_t now = mono_ns();
        if (now >= deadline) return -1;
        if (seen_n == o->peers && all_at > 0 && (now - all_at) >= (uint64_t)SYNC_QUIET_MS * 1000000ULL) return 0;
        if (last_post == 0 || (now - last_post) >= (uint64_t)SYNC_PING_MS * 1000000ULL) {
            (void)post_hello(ch, o); last_post = now;
        }
        struct timespec ts = {0, 10000000L};
        struct pollfd pfd = {ch->fd, POLLIN, 0};
        if (ppoll(&pfd, 1, &ts, NULL) > 0) {
            ssize_t n = recvfrom(ch->fd, rx, sizeof(rx), MSG_DONTWAIT, NULL, NULL);
            if (n > 0) {
                msg_head_t h;
                if (raw_head_unpack(rx, (size_t)n, ch, &h) && h.kind == MSG_HELLO &&
                    h.origin < o->peers && !seen[h.origin]) {
                    seen[h.origin] = true; seen_n++;
                    if (seen_n == o->peers) { all_at = mono_ns(); (void)post_hello(ch, o); }
                }
            }
        }
    }
    return -1;
}

static int confirm_consistency(const raw_chan_t *ch, const opts_t *o, uint64_t final_phase, uint64_t final_stamp) {
    bool seen[PEER_MAX];
    uint64_t stamps[PEER_MAX];
    memset(seen, 0, sizeof(seen)); memset(stamps, 0, sizeof(stamps));
    seen[o->id] = true; stamps[o->id] = final_stamp;
    uint32_t seen_n = 1U;
    uint64_t deadline = mono_ns() + (uint64_t)ATTEST_DEADLINE_S * 1000000000ULL;
    uint64_t last_post = 0, all_at = 0;
    uint8_t rx[256];

    while (mono_ns() < deadline) {
        uint64_t now = mono_ns();
        if (seen_n == o->peers && all_at > 0 && (now - all_at) >= 150000000ULL) break;
        if (last_post == 0 || (now - last_post) >= (uint64_t)ATTEST_PING_MS * 1000000ULL) {
            (void)post_attest(ch, o, final_phase, final_stamp); last_post = now;
        }
        struct timespec ts = {0, 10000000L};
        struct pollfd pfd = {ch->fd, POLLIN, 0};
        if (ppoll(&pfd, 1, &ts, NULL) > 0) {
            ssize_t n = recvfrom(ch->fd, rx, sizeof(rx), MSG_DONTWAIT, NULL, NULL);
            if (n > 0) {
                msg_head_t h;
                if (raw_head_unpack(rx, (size_t)n, ch, &h) && h.kind == MSG_ATTEST &&
                    h.origin < o->peers && !seen[h.origin]) {
                    seen[h.origin] = true; stamps[h.origin] = h.stamp; seen_n++;
                    if (seen_n == o->peers) { all_at = mono_ns(); (void)post_attest(ch, o, final_phase, final_stamp); }
                }
            }
        }
    }
    int ok = (seen_n == o->peers);
    for (uint32_t i = 0; i < o->peers; i++) if (!seen[i] || stamps[i] != final_stamp) ok = 0;
    printf("\n--- Итоговая сверка ---\nУзел %u, состояние=%" PRIu64 ", видел %u/%u узлов: %s\n",
           o->id, final_stamp, seen_n, o->peers, ok ? "СОГЛАСОВАНО" : "РАСХОЖДЕНИЕ");
    return ok ? 0 : 1;
}

static inline uint64_t aggregate_state(uint64_t mine, const cycle_out_t *co, const opts_t *o) {
    uint64_t best = mine;
    bool all_same = true;
    for (uint32_t i = 0; i < o->peers; i++) {
        if (i == o->id) continue;
        if (!co->peer_got[i]) { all_same = false; continue; }
        if (co->peer_stamp[i] > best) best = co->peer_stamp[i];
        if (co->peer_stamp[i] != mine) all_same = false;
    }
    if (all_same && co->peer_ok == o->peers - 1U) best += 1ULL;
    return best;
}

static int metrics_init(metrics_t *m, size_t prealloc_cap) {
    memset(m, 0, sizeof(*m));
    m->values = (double *)calloc(prealloc_cap, sizeof(double));
    if (!m->values) return -1;
    m->cap = prealloc_cap;
    return 0;
}

static inline void metrics_push(metrics_t *m, double v_us, double first_us, double wait_us) {
    m->total_seen++;
    m->first_peer_sum += first_us;
    m->wait_all_sum += wait_us;
    if (m->size < m->cap) m->values[m->size++] = v_us;
    if (v_us < 100.0) m->under100++; else m->over100++;
    if (v_us < 150.0) m->under150++;
    if (v_us < 200.0) m->fast++; else m->slow++;
    size_t b = 15U;
    for (size_t i = 0; i < 15U; i++) if (v_us < BAND_EDGES[i]) { b = i; break; }
    m->bands[b]++;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double pct(const double *s, size_t n, double p) {
    if (n == 0) return 0.0;
    double idx = (p / 100.0) * (double)(n - 1U);
    size_t lo = (size_t)idx, hi = (lo + 1U < n) ? lo + 1U : lo;
    double frac = idx - (double)lo;
    return s[lo] * (1.0 - frac) + s[hi] * frac;
}

static void metrics_report(const metrics_t *m, const opts_t *o, const raw_chan_t *ch) {
#if defined(__x86_64__) && defined(__SSE4_2__)
    const char *crc_mode = o->no_crc ? "off" : "SSE4.2-HW";
#else
    const char *crc_mode = o->no_crc ? "off" : "SW-table";
#endif
    printf("\n--- Метрики цикла Raw Ethernet (узел %u, узлов %u, блок %u Б, MTU %u, CRC=%s, %u с) ---\n",
           o->id, o->peers, o->block, ch->mtu, crc_mode, o->run_s);
    if (m->total_seen == 0) return;
    double *sorted = (double *)malloc(m->size * sizeof(double));
    if (sorted && m->size > 0) {
        memcpy(sorted, m->values, m->size * sizeof(double));
        qsort(sorted, m->size, sizeof(double), cmp_double);
        double sum = 0.0;
        for (size_t i = 0; i < m->size; i++) sum += sorted[i];
        double mean = sum / (double)m->size;
        double vs = 0.0;
        for (size_t i = 0; i < m->size; i++) { double d = sorted[i] - mean; vs += d * d; }
        double sd = sqrt(vs / (double)m->size);
        printf("n=%zu  min=%.2f  mean=%.2f  p50=%.2f  p90=%.2f  p95=%.2f  p99=%.2f  p99.9=%.2f  max=%.2f  sd=%.2f мкс\n",
               m->size, sorted[0], mean,
               pct(sorted, m->size, 50.0), pct(sorted, m->size, 90.0),
               pct(sorted, m->size, 95.0), pct(sorted, m->size, 99.0),
               pct(sorted, m->size, 99.9), sorted[m->size - 1U], sd);
    }
    free(sorted);
    printf("доля <100 мкс: %.4f%% (>=100 мкс: %" PRIu64 ")  |  <150 мкс: %.4f%%  |  <200 мкс: %.4f%%\n",
           100.0 * (double)m->under100 / (double)m->total_seen, m->over100,
           100.0 * (double)m->under150 / (double)m->total_seen,
           100.0 * (double)m->fast / (double)m->total_seen);
    printf("\nГистограмма (длительность полного цикла):\n");
    double lo = 0.0;
    for (size_t i = 0; i < 15U; i++) {
        printf("  [%7.0f .. %7.0f) мкс : %" PRIu64 "\n", lo, BAND_EDGES[i], m->bands[i]);
        lo = BAND_EDGES[i];
    }
    printf("  [%7.0f ..     inf) мкс : %" PRIu64 "\n", lo, m->bands[15]);
}

static size_t compute_prealloc_rows(const opts_t *o) {
    if (o->max_rows > 0U) return (size_t)o->max_rows;
    uint64_t est = (uint64_t)o->run_s * 120000ULL;
    if (est < 15000000ULL) est = 15000000ULL;
    if (est > 35000000ULL) est = 35000000ULL;
    return (size_t)est;
}

static void flush_csv_after_test(FILE *csv, const opts_t *o, const csv_row_t *rows, size_t count) {
    if (!csv) return;
    char *csv_mem = (char *)malloc(CSV_STREAM_BYTES);
    if (csv_mem) setvbuf(csv, csv_mem, _IOFBF, CSV_STREAM_BYTES);
    fprintf(csv, "node,phase,prep_us,tx_us,cycle_us,wait_us,merge_us,peers,retry,rc,rtt_first_us\n");
    for (size_t i = 0; i < count; i++) {
        const csv_row_t *r = &rows[i];
        fprintf(csv, "%u,%" PRIu64 ",%.3f,%.3f,%.3f,%.3f,%.3f,%u,%u,%d,%.3f\n",
                o->id, r->phase, r->prep_us, r->tx_us, r->cycle_us,
                r->wait_us, r->merge_us, (unsigned)r->peers, (unsigned)r->retry,
                r->rc, r->rtt_first_us);
    }
    fclose(csv);
    free(csv_mem);
}


/* Задание 3: независимый диагностический режим. */
#define CFG_LIMIT 4096U
#define CFG_KEYS 7U
static const char *cfg_keys[CFG_KEYS] = {"id", "peers", "iface", "block", "run", "cpu", "skip"};
typedef struct {
    char value[CFG_KEYS][256];
    bool seen[CFG_KEYS];
} project_config_t;

/* Формат: key=value, одна пара в строке; пустые строки и # допустимы. */
static int read_config_bytes(const uint8_t *data, size_t len, project_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    if (len > CFG_LIMIT || memchr(data, 0, len)) return -1;
    size_t pos = 0;
    while (pos < len) {
        size_t start = pos;
        while (pos < len && data[pos] != '\n') ++pos;
        size_t end = pos;
        if (pos < len) ++pos;
        if (end > start && data[end-1] == '\r') --end;
        if (end == start || data[start] == '#') continue;
        size_t eq = start;
        while (eq < end && data[eq] != '=') ++eq;
        if (eq == end || eq == start || eq+1 == end) return -1;
        size_t k;
        for (k = 0; k < CFG_KEYS; ++k)
            if (strlen(cfg_keys[k]) == eq-start && !memcmp(data+start,cfg_keys[k],eq-start)) break;
        if (k == CFG_KEYS || cfg->seen[k] || end-eq-1 >= sizeof(cfg->value[k])) return -1;
        for (size_t i=eq+1; i<end; ++i) if (data[i] < 33 || data[i] > 126) return -1;
        memcpy(cfg->value[k], data+eq+1, end-eq-1);
        cfg->seen[k] = true;
    }
    if (!cfg->seen[0] || !cfg->seen[1] || !cfg->seen[2]) return -1;
    uint32_t id, peers, tmp;
    if (num_in_range(cfg->value[0],0,PEER_MAX-1,&id) ||
        num_in_range(cfg->value[1],PEER_MIN,PEER_MAX,&peers) || id >= peers ||
        strlen(cfg->value[2]) >= IFNAMSIZ) return -1;
    const uint32_t lo[] = {0,0,0,BLOCK_BYTE_MIN,1,0,0};
    const uint32_t hi[] = {0,0,0,MTU_MAX*FRAG_SLOT_MAX,RUN_MAX_S,1023,SKIP_MAX};
    for (size_t k=3; k<CFG_KEYS; ++k)
        if (cfg->seen[k] && num_in_range(cfg->value[k],lo[k],hi[k],&tmp)) return -1;
    return 0;
}
static int read_config_file(const char *path, project_config_t *cfg) {
    uint8_t buf[CFG_LIMIT+1];
    FILE *f = fopen(path,"rb");
    if (!f) return -1;
    size_t n = fread(buf,1,sizeof(buf),f);
    int err = ferror(f);
    fclose(f);
    return err ? -1 : read_config_bytes(buf,n,cfg);
}
__attribute__((noinline)) static void deliberate_crash(void) {
    raise(SIGABRT);
}

int main(int argc, char **argv) {
    /* Дополнительные режимы не затрагивают штатный рабочий цикл. */
    if (argc == 2 && !strcmp(argv[1], "--test-crash")) {
        deliberate_crash();
        return 1;
    }
    if (argc == 3 && (!strcmp(argv[1], "--config") || !strcmp(argv[1], "--check-config"))) {
        project_config_t cfg;
        if (read_config_file(argv[2], &cfg)) {
            fprintf(stderr, "Ошибка конфигурации: %s\n", argv[2]);
            return 2;
        }
        if (!strcmp(argv[1], "--check-config")) {
            for (size_t k=0;k<CFG_KEYS;++k) if (cfg.seen[k]) printf("%s=%s\n",cfg_keys[k],cfg.value[k]);
            puts("Конфигурация корректна");
            return 0;
        }
        char flags[CFG_KEYS][32];
        char *args[2*CFG_KEYS+2];
        int n=0; args[n++]=argv[0];
        for (size_t k=0;k<CFG_KEYS;++k) if (cfg.seen[k]) {
            snprintf(flags[k],sizeof(flags[k]),"--%s",cfg_keys[k]);
            args[n++]=flags[k]; args[n++]=cfg.value[k];
        }
        args[n]=NULL;
        return main(n,args);
    }

    opts_t o;
    bool want_help = false;
    opts_defaults(&o);
    if (parse_cli(argc, argv, &o, &want_help) != 0) {
        fprintf(stderr, "Ошибка аргументов. Используйте --help\n");
        return 1;
    }
    if (want_help) { usage(argv[0]); return 0; }
    if (o.peers < PEER_MIN || o.peers > PEER_MAX || o.id >= o.peers) return 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = catch_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    if (!o.no_crc) crc_setup();

    raw_chan_t ch;
    if (init_raw_channel(&o, &ch) != 0) return 1;
    uint32_t pieces = (o.block + ch.frag_cap - 1U) / ch.frag_cap;
    if (pieces == 0U || pieces > FRAG_SLOT_MAX) { close(ch.fd); return 1; }

    FILE *csv = NULL;
    csv_row_t *csv_rows = NULL;
    size_t csv_cap = 0, csv_cnt = 0;
    size_t prealloc_rows = compute_prealloc_rows(&o);

    if (o.csv_path[0]) {
        csv = fopen(o.csv_path, "w");
        if (!csv) { close(ch.fd); return 1; }
        csv_rows = (csv_row_t *)calloc(prealloc_rows, sizeof(csv_row_t));
        if (!csv_rows) { fclose(csv); close(ch.fd); return 1; }
        csv_cap = prealloc_rows;
    }

    size_t block_stride = ((size_t)o.block + 63U) & ~63U;
    uint8_t *block = (uint8_t *)aligned_alloc(64, block_stride);
    uint8_t *peer_rx_pool = (uint8_t *)aligned_alloc(64, block_stride * (size_t)o.peers);
    uint32_t *piece_crcs = (uint32_t *)calloc(pieces, sizeof(uint32_t));
    rx_ctx_t *rx = rx_ctx_create();
    metrics_t metrics;
    if (!block || !peer_rx_pool || !piece_crcs || !rx || metrics_init(&metrics, prealloc_rows) != 0) return 1;

    memset(peer_rx_pool, 0, block_stride * (size_t)o.peers);
    for (uint32_t i = 0; i < o.block; i++) block[i] = (uint8_t)((i + o.id) & 0xFFU);

    tx_ctx_t tx;
    if (tx_ctx_init(&tx, &ch, &o, block, piece_crcs, pieces) != 0) return 1;

    int dma_fd = o.lock_cstates ? lock_cpu_dma_latency() : -1;
    apply_realtime_tuning(&o);

    if (sync_peers(&ch, &o) != 0) return 1;

    uint64_t stamp = 0, phase = 0, measured = 0;
    volatile uint64_t sink_digest = 0;
    uint64_t t_run_start = mono_ns();
    uint64_t t_end = t_run_start + (uint64_t)o.run_s * 1000000000ULL;

    while (!g_halt && mono_ns() < t_end) {
        uint64_t t0 = mono_ns();
        embed_stamp(block, stamp);
        process_tx_block_in_memory(block, o.block, phase);
        if (!o.no_crc) {
            for (uint32_t pi = 0; pi < pieces; pi++) {
                uint32_t off = pi * ch.frag_cap;
                uint32_t plen = o.block - off;
                if (plen > ch.frag_cap) plen = ch.frag_cap;
                piece_crcs[pi] = crc_of(block + off, plen);
            }
        }
        uint64_t t1 = mono_ns();
        double prep_us = (double)(t1 - t0) / 1000.0;

        double tx_total = 0.0, wait_total = 0.0;
        uint32_t retries = 0;
        cycle_out_t co;
        memset(&co, 0, sizeof(co));

        for (uint32_t attempt = 0; attempt <= o.retry; attempt++) {
            double tx_us = 0.0;
            (void)post_block_mmsg(ch.fd, &tx, phase, stamp, piece_crcs, &tx_us);
            tx_total += tx_us;
            co = wait_round(&ch, rx, peer_rx_pool, block_stride, &o, phase, pieces);
            wait_total += co.blocked_us;
            if (co.rc == CYCLE_READY || co.rc == CYCLE_FORWARD || co.rc == CYCLE_STOPPED) break;
            if (attempt < o.retry) retries++;
        }
        if (co.rc == CYCLE_STOPPED) break;

        uint64_t t2 = mono_ns();
        if (co.rc == CYCLE_READY) {
            stamp = aggregate_state(stamp, &co, &o);
            sink_digest ^= co.rx_digest;
        }
        uint64_t t3 = mono_ns();
        double merge_us = (double)(t3 - t2) / 1000.0;
        double cycle_us = prep_us + tx_total + wait_total + merge_us;

        if (phase >= o.skip && co.rc == CYCLE_READY) {
            metrics_push(&metrics, cycle_us, co.first_peer_us, wait_total);
            measured++;
            if (o.warn_us > 0U && cycle_us > (double)o.warn_us) {
                double elapsed_s = (double)(t3 - t_run_start) / 1e9;
                fprintf(stderr,
                        "[узел %u] >%u мкс! t=%.3f с | фаза=%" PRIu64 " | cycle=%.2f мкс (prep=%.2f, tx=%.2f, wait=%.2f, merge=%.2f, first=%.2f)\n",
                        o.id, o.warn_us, elapsed_s, phase, cycle_us,
                        prep_us, tx_total, wait_total, merge_us, co.first_peer_us);
            }
        }

        if (csv_rows && csv_cnt < csv_cap) {
            csv_row_t *r = &csv_rows[csv_cnt++];
            r->phase = phase; r->prep_us = (float)prep_us; r->tx_us = (float)tx_total;
            r->cycle_us = (float)cycle_us; r->wait_us = (float)wait_total;
            r->merge_us = (float)merge_us; r->rtt_first_us = (float)co.first_peer_us;
            r->peers = (uint16_t)co.peer_ok; r->retry = (uint16_t)retries; r->rc = (int32_t)co.rc;
        }
        if (co.rc == CYCLE_FORWARD && co.jump_to > phase) phase = co.jump_to;
        else phase++;
    }

    (void)sink_digest;
    int vrc = confirm_consistency(&ch, &o, phase, stamp);
    metrics_report(&metrics, &o, &ch);
    printf("Всего циклов=%" PRIu64 ", измерено успешно=%" PRIu64 "\n", phase, measured);
    flush_csv_after_test(csv, &o, csv_rows, csv_cnt);

    if (dma_fd >= 0) close(dma_fd);
    tx_ctx_free(&tx); free(metrics.values); free(rx);
    free(block); free(peer_rx_pool); free(piece_crcs); free(csv_rows);
    close(ch.fd);
    return vrc;
}
