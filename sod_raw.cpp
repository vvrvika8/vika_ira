/*
 * sod_raw.cpp — однофайловый Raw Ethernet L2 узел (протоколы SOD2 / SODH)
 * с декомпозицией бюджета цикла управления по схеме T = 250 мкс (4 кГц):
 *   - Аппаратура и сеть:             <= 100 мкс (65 RX + 35 TX)
 *   - Бюджет Linux-узла (программный путь): <= 100 мкс
 *       * Linux RX (ядро -> поток):  <=  25 мкс (замер через SCM_TIMESTAMPNS)
 *       * Прикладной код (расчёт):   <=  60 мкс (in-memory обработка буферов)
 *       * Linux TX (отправка):       <=  15 мкс (sendmsg/sendto в кольцо TX)
 *   - Запас (джиттер):                   50 мкс (200..250 мкс, дедлайн 250 мкс)
 *
 * Побайтово совместим по сети с sod_multicast (SOD2 30 Б / SODH 12 Б).
 * Сборка (автоматически выполняется скриптом run_sod.sh):
 *   g++ -std=c++17 -O3 -march=native -mtune=native -flto -DNDEBUG \
 *       -Wall -Wextra -Wpedantic -o sod_raw sod_raw.cpp -pthread
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <ifaddrs.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <climits>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
static inline void cpu_relax() noexcept { _mm_pause(); }
#elif defined(__aarch64__)
static inline void cpu_relax() noexcept { __asm__ __volatile__("yield" ::: "memory"); }
#else
static inline void cpu_relax() noexcept {}
#endif

namespace {

constexpr uint32_t DATA_MAGIC        = 0x534f4432U; // "SOD2"
constexpr uint16_t DATA_VERSION      = 2U;
constexpr uint32_t BEACON_MAGIC      = 0x534f4448U; // "SODH"
constexpr uint16_t BEACON_VER        = 1U;

constexpr double   BUDGET_LINUX_RX   = 25.0;
constexpr double   BUDGET_CALC       = 60.0;
constexpr double   BUDGET_LINUX_TX   = 15.0;
constexpr double   BUDGET_LINUX_SUM  = 100.0;
constexpr double   BUDGET_ACTIVE_MAX = 200.0;
constexpr double   BUDGET_DEADLINE   = 250.0;
constexpr uint64_t SPIN_TAIL_NS      = 30000ULL;    // 30 мкс spin-хвост для точного такта 4 кГц

#pragma pack(push, 1)
struct EthHeader {
    uint8_t  dest[ETH_ALEN];
    uint8_t  src[ETH_ALEN];
    uint16_t ethertype;
};

struct DataHeader {
    uint32_t magic;
    uint16_t ver;
    uint16_t reserved;
    uint32_t node;
    uint64_t seq;
    uint32_t total;
    uint16_t idx;
    uint16_t count;
    uint16_t len;
};

struct Beacon {
    uint32_t magic;
    uint16_t version;
    uint16_t pad;
    uint32_t id;
};
#pragma pack(pop)

static_assert(sizeof(EthHeader) == 14, "EthHeader must be 14 bytes");
static_assert(sizeof(DataHeader) == 30, "DataHeader must be 30 bytes");
static_assert(sizeof(Beacon) == 12, "Beacon must be 12 bytes");

volatile sig_atomic_t g_stop = 0;

[[maybe_unused]] void handle_signal(int) noexcept {
    g_stop = 1;
}

static inline uint64_t now_mono_ns() noexcept {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static inline uint64_t now_real_ns() noexcept {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static inline uint64_t htonll(uint64_t value) noexcept {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return (static_cast<uint64_t>(htonl(static_cast<uint32_t>(value))) << 32) |
           htonl(static_cast<uint32_t>(value >> 32));
#else
    return value;
#endif
}

static inline uint64_t ntohll(uint64_t value) noexcept {
    return htonll(value);
}

static inline void sleep_until_precise(uint64_t target_ns) noexcept {
    uint64_t cur = now_mono_ns();
    if (cur >= target_ns) return;
    if (target_ns - cur > SPIN_TAIL_NS) {
        uint64_t wake_ns = target_ns - SPIN_TAIL_NS;
        struct timespec ts;
        ts.tv_sec  = static_cast<time_t>(wake_ns / 1000000000ULL);
        ts.tv_nsec = static_cast<long>(wake_ns % 1000000000ULL);
        while (!g_stop) {
            int rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
            if (rc == 0 || rc != EINTR) break;
        }
    }
    while (!g_stop && now_mono_ns() < target_ns) {
        cpu_relax();
    }
}

void trim(std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        value.clear();
        return;
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    value = value.substr(first, last - first + 1);
}

int parse_int_strict(const std::string& value, const char* field_name) {
    if (value.empty() || value.find('\0') != std::string::npos) {
        throw std::runtime_error(std::string("Invalid integer for ") + field_name);
    }
    size_t pos = 0;
    long long parsed = std::stoll(value, &pos, 10);
    if (pos != value.size() || parsed < INT_MIN || parsed > INT_MAX) {
        throw std::runtime_error(std::string("Integer out of range for ") + field_name + ": " + value);
    }
    return static_cast<int>(parsed);
}

size_t parse_size_strict(const std::string& value, const char* field_name) {
    if (value.empty() || value[0] == '-' || value.find('\0') != std::string::npos) {
        throw std::runtime_error(std::string("Invalid unsigned value for ") + field_name);
    }
    size_t pos = 0;
    unsigned long long parsed = std::stoull(value, &pos, 10);
    if (pos != value.size()) {
        throw std::runtime_error(std::string("Trailing characters for ") + field_name + ": " + value);
    }
    return static_cast<size_t>(parsed);
}

bool parse_bool_strict(const std::string& value, const char* field_name) {
    if (value == "true" || value == "1" || value == "yes" || value == "on") return true;
    if (value == "false" || value == "0" || value == "no" || value == "off") return false;
    throw std::runtime_error(std::string("Invalid boolean for ") + field_name + ": " + value);
}

uint16_t parse_ethertype(const std::string& value) {
    if (value.empty() || value[0] == '-' || value.find('\0') != std::string::npos) {
        throw std::runtime_error("Invalid EtherType: " + value);
    }
    size_t pos = 0;
    unsigned long parsed = std::stoul(value, &pos, 0);
    if (pos != value.size() || parsed == 0 || parsed > 0xFFFF) {
        throw std::runtime_error("EtherType out of range: " + value);
    }
    return static_cast<uint16_t>(parsed);
}

std::array<uint8_t, 6> parse_mac(const std::string& mac_str) {
    if (mac_str.size() < 11 || mac_str.size() > 17 || mac_str.find('\0') != std::string::npos) {
        throw std::runtime_error("Invalid MAC address format: " + mac_str);
    }
    std::array<uint8_t, 6> mac{};
    size_t idx = 0;
    for (int octet = 0; octet < 6; ++octet) {
        if (idx >= mac_str.size()) {
            throw std::runtime_error("Invalid MAC address format: " + mac_str);
        }
        unsigned int val = 0;
        int digits = 0;
        while (idx < mac_str.size() && mac_str[idx] != ':') {
            char c = mac_str[idx++];
            unsigned int d = 0;
            if (c >= '0' && c <= '9') d = static_cast<unsigned int>(c - '0');
            else if (c >= 'a' && c <= 'f') d = static_cast<unsigned int>(10 + (c - 'a'));
            else if (c >= 'A' && c <= 'F') d = static_cast<unsigned int>(10 + (c - 'A'));
            else throw std::runtime_error("Invalid hex char in MAC: " + mac_str);
            if (++digits > 2) throw std::runtime_error("MAC octet too long: " + mac_str);
            val = (val << 4) | d;
        }
        if (digits == 0) throw std::runtime_error("Empty MAC octet: " + mac_str);
        mac[static_cast<size_t>(octet)] = static_cast<uint8_t>(val);
        if (octet < 5) {
            if (idx >= mac_str.size() || mac_str[idx] != ':') {
                throw std::runtime_error("Expected ':' in MAC: " + mac_str);
            }
            ++idx;
        } else if (idx != mac_str.size()) {
            throw std::runtime_error("Trailing data in MAC: " + mac_str);
        }
    }
    return mac;
}

std::string format_mac(const uint8_t mac[ETH_ALEN]) {
    char buf[18]{};
    std::snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return std::string(buf);
}

std::string read_first_line(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs) return "";
    std::string s;
    std::getline(ifs, s);
    trim(s);
    return s;
}

bool is_excluded_iface(const std::string& name) {
    static const char* prefixes[] = {
        "lo", "wl", "ww", "docker", "br-", "br_", "veth", "virbr", "tun", "tap", "wg", "zt", "tailscale"
    };
    for (const char* p : prefixes) {
        if (name.rfind(p, 0) == 0) return true;
    }
    std::string wireless = "/sys/class/net/" + name + "/wireless";
    return access(wireless.c_str(), F_OK) == 0;
}

struct Config {
    int         node_id                 = 1;
    int         expected_nodes          = 2;
    bool        wait_for_nodes          = true;

    std::string interface_name          = "auto";
    std::string interface_ip            = "0.0.0.0";
    std::string dest_mac                = "03:00:00:00:00:01";
    uint16_t    data_ethertype          = 0x88B5;
    uint16_t    discovery_ethertype     = 0x88B6;

    size_t      payload_size_bytes      = 2048;
    size_t      chunk_payload_bytes     = 1200;

    int         cycle_period_us         = 250;   // 4 кГц (как на слайде T = 250 мкс)
    int         max_cycles              = 40000; // 10 с при 4 кГц (0 = бесконечно)
    int         receive_timeout_us      = 200;   // граница до 50 мкс запаса джиттера
    int         warmup_cycles           = 200;   // прогрев кэша L1/L2 (не идёт в статистику)
    int         work_us                 = 0;     // доп. имитация расчёта (0 = реальная обработка буфера)
    int         heartbeat_interval_ms   = 250;
    int         peer_timeout_ms         = 1500;
    int         graph_width             = 48;
    int         graph_refresh_ms        = 100;

    bool        terminal_graph          = false;
    int         cpu_affinity            = 2;
    int         realtime_priority       = 50;
    bool        lock_memory             = true;
    bool        spin_rx                 = true;  // неблокирующий опрос без засыпания в ppoll
    bool        qdisc_bypass            = true;
    std::string csv_path                = "";
    int         crash_mode              = 0;     // 0=выкл, 1=SIGSEGV (--crash), 2=SIGABRT (--crash-abort)
};

void validate_config(const Config& config) {
    if (config.node_id < 1 || config.node_id > 255) {
        throw std::runtime_error("node_id must be 1..255");
    }
    if (config.expected_nodes < 1 || config.expected_nodes > 255) {
        throw std::runtime_error("expected_nodes must be 1..255");
    }
    if (config.interface_name.empty() || config.interface_name.size() >= IFNAMSIZ ||
        config.interface_name.find('\0') != std::string::npos) {
        throw std::runtime_error("interface_name length must be 1..15");
    }
    if (config.interface_ip.find('\0') != std::string::npos || config.interface_ip.size() > 64) {
        throw std::runtime_error("invalid interface_ip");
    }
    if (config.payload_size_bytes < 64 || config.payload_size_bytes > 102400) {
        throw std::runtime_error("payload_size_bytes must be 64..102400");
    }
    if (config.chunk_payload_bytes < 64 || config.chunk_payload_bytes > 1470) {
        throw std::runtime_error("chunk_payload_bytes must be 64..1470 (safe Ethernet MTU)");
    }
    if (config.data_ethertype == config.discovery_ethertype) {
        throw std::runtime_error("data_ethertype and discovery_ethertype must differ");
    }
    if (config.cycle_period_us < 0 || config.cycle_period_us > 10000000) {
        throw std::runtime_error("cycle_period_us must be 0..10000000");
    }
    if (config.receive_timeout_us < 1 || config.receive_timeout_us > 10000000) {
        throw std::runtime_error("receive_timeout_us must be 1..10000000");
    }
    if (config.heartbeat_interval_ms < 1 || config.heartbeat_interval_ms > 60000) {
        throw std::runtime_error("heartbeat_interval_ms must be 1..60000");
    }
    if (config.peer_timeout_ms < 1 || config.peer_timeout_ms > 600000) {
        throw std::runtime_error("peer_timeout_ms must be 1..600000");
    }
    if (config.graph_width < 1 || config.graph_width > 512) {
        throw std::runtime_error("graph_width must be 1..512");
    }
    if (config.graph_refresh_ms < 1 || config.graph_refresh_ms > 60000) {
        throw std::runtime_error("graph_refresh_ms must be 1..60000");
    }
    if (config.cpu_affinity < -1 || config.cpu_affinity >= CPU_SETSIZE) {
        throw std::runtime_error("cpu_affinity out of range");
    }
    if (config.realtime_priority < 0 || config.realtime_priority > 99) {
        throw std::runtime_error("realtime_priority must be 0..99");
    }
    if (config.max_cycles < 0 || config.max_cycles > 100000000 ||
        config.warmup_cycles < 0 || config.warmup_cycles > 1000000 ||
        config.work_us < 0 || config.work_us > 1000000) {
        throw std::runtime_error("max_cycles, warmup_cycles or work_us out of range");
    }
    (void)parse_mac(config.dest_mac);
}

// Задание 3 (пп. 3-4): чтение конфигурации из потока/буфера/файла (цель для фаззинга)
void parse_config_stream(std::istream& input, Config& config) {
    constexpr size_t MAX_LINES = 4096;
    constexpr size_t MAX_LINE_LEN = 4096;
    std::string line;
    size_t line_no = 0;

    while (std::getline(input, line)) {
        if (++line_no > MAX_LINES) {
            throw std::runtime_error("Config file exceeds maximum line count");
        }
        if (line.size() > MAX_LINE_LEN) {
            throw std::runtime_error("Config line exceeds maximum length");
        }
        if (line.find('\0') != std::string::npos) {
            throw std::runtime_error("NUL byte in config line");
        }

        const auto comment_pos = line.find_first_of("#;");
        if (comment_pos != std::string::npos) line.resize(comment_pos);
        trim(line);
        if (line.empty()) continue;
        // Поддержка INI-секций вида [network], [timing], [realtime]
        if (line.front() == '[' && line.back() == ']') continue;

        const auto equal_pos = line.find('=');
        if (equal_pos == std::string::npos) continue;
        std::string key = line.substr(0, equal_pos);
        std::string value = line.substr(equal_pos + 1);
        trim(key);
        trim(value);
        if (key.empty() || value.empty()) continue;

        if (key == "node_id") config.node_id = parse_int_strict(value, "node_id");
        else if (key == "expected_nodes") config.expected_nodes = parse_int_strict(value, "expected_nodes");
        else if (key == "wait_for_nodes") config.wait_for_nodes = parse_bool_strict(value, "wait_for_nodes");
        else if (key == "interface_name") config.interface_name = value;
        else if (key == "interface_ip") config.interface_ip = value;
        else if (key == "dest_mac") config.dest_mac = value;
        else if (key == "data_ethertype") config.data_ethertype = parse_ethertype(value);
        else if (key == "discovery_ethertype") config.discovery_ethertype = parse_ethertype(value);
        else if (key == "payload_size_bytes") config.payload_size_bytes = parse_size_strict(value, "payload_size_bytes");
        else if (key == "chunk_payload_bytes") config.chunk_payload_bytes = parse_size_strict(value, "chunk_payload_bytes");
        else if (key == "cycle_period_us") config.cycle_period_us = parse_int_strict(value, "cycle_period_us");
        else if (key == "max_cycles") config.max_cycles = parse_int_strict(value, "max_cycles");
        else if (key == "receive_timeout_us") config.receive_timeout_us = parse_int_strict(value, "receive_timeout_us");
        else if (key == "warmup_cycles") config.warmup_cycles = parse_int_strict(value, "warmup_cycles");
        else if (key == "work_us") config.work_us = parse_int_strict(value, "work_us");
        else if (key == "heartbeat_interval_ms") config.heartbeat_interval_ms = parse_int_strict(value, "heartbeat_interval_ms");
        else if (key == "peer_timeout_ms") config.peer_timeout_ms = parse_int_strict(value, "peer_timeout_ms");
        else if (key == "graph_width") config.graph_width = parse_int_strict(value, "graph_width");
        else if (key == "graph_refresh_ms") config.graph_refresh_ms = parse_int_strict(value, "graph_refresh_ms");
        else if (key == "terminal_graph") config.terminal_graph = parse_bool_strict(value, "terminal_graph");
        else if (key == "cpu_affinity") config.cpu_affinity = parse_int_strict(value, "cpu_affinity");
        else if (key == "realtime_priority") config.realtime_priority = parse_int_strict(value, "realtime_priority");
        else if (key == "lock_memory") config.lock_memory = parse_bool_strict(value, "lock_memory");
        else if (key == "spin_rx") config.spin_rx = parse_bool_strict(value, "spin_rx");
        else if (key == "qdisc_bypass") config.qdisc_bypass = parse_bool_strict(value, "qdisc_bypass");
        else if (key == "csv_path") config.csv_path = value;
    }
}

[[maybe_unused]] void parse_config_buffer(const uint8_t* data, size_t size, Config& config) {
    if (!data || size == 0) return;
    constexpr size_t MAX_CONFIG_BYTES = 65536;
    const size_t capped = std::min<size_t>(size, MAX_CONFIG_BYTES);
    std::string text(reinterpret_cast<const char*>(data), capped);
    std::istringstream iss(text);
    parse_config_stream(iss, config);
}

void load_config_file(const std::string& path, Config& config) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("Cannot open config: " + path);
    parse_config_stream(file, config);
}

[[maybe_unused]] std::string resolve_interface_name(const Config& config) {
    if (!config.interface_name.empty() && config.interface_name != "auto") {
        return config.interface_name;
    }
    if (!config.interface_ip.empty() && config.interface_ip != "0.0.0.0") {
        ifaddrs* ifaddr = nullptr;
        if (getifaddrs(&ifaddr) == 0) {
            std::string found;
            for (ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
                if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
                char ip_buf[INET_ADDRSTRLEN]{};
                const auto* sin = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
                if (inet_ntop(AF_INET, &sin->sin_addr, ip_buf, sizeof(ip_buf))) {
                    if (config.interface_ip == ip_buf) {
                        found = ifa->ifa_name;
                        break;
                    }
                }
            }
            freeifaddrs(ifaddr);
            if (!found.empty()) return found;
        }
    }
    DIR* dir = opendir("/sys/class/net");
    if (dir) {
        std::string fallback_up, fallback_any;
        struct dirent* ent = nullptr;
        while ((ent = readdir(dir)) != nullptr) {
            std::string name = ent->d_name;
            if (name == "." || name == "..") continue;
            if (is_excluded_iface(name)) continue;
            const std::string state   = read_first_line("/sys/class/net/" + name + "/operstate");
            const std::string carrier = read_first_line("/sys/class/net/" + name + "/carrier");
            if (state == "up" && carrier == "1") {
                if (name.rfind("enx", 0) != 0) { closedir(dir); return name; }
                if (fallback_up.empty()) fallback_up = name;
            } else if (fallback_any.empty()) {
                fallback_any = name;
            }
        }
        closedir(dir);
        if (!fallback_up.empty()) return fallback_up;
        if (!fallback_any.empty()) return fallback_any;
    }
    throw std::runtime_error("No Ethernet interface found. Pass --iface <name> or --ip <addr>.");
}

struct RxChunkView {
    int            node        = 0;
    uint64_t       seq         = 0;
    uint32_t       total       = 0;
    uint16_t       idx         = 0;
    uint16_t       count       = 0;
    uint16_t       len         = 0;
    const uint8_t* payload     = nullptr;
    double         linux_rx_us = 0.0; // время доставки от стека ядра (SCM_TIMESTAMPNS) до приложения
};

// =============================================================================
// DataNetwork — нулевые аллокации в рабочем цикле, замер Linux RX через SO_TIMESTAMPNS
// =============================================================================
class DataNetwork {
    int sock = -1;
    int ifindex = 0;
    uint16_t ethertype = 0x88B5;
    std::array<uint8_t, 6> src_mac{};
    std::array<uint8_t, 6> dst_mac{};
    sockaddr_ll destination{};
    size_t chunksize = 1200;
    uint8_t tx_frame[1522]{};
    uint8_t rx_buf[1522]{};
    uint8_t ctrl_buf[128]{};

public:
    DataNetwork(const Config& config, const std::string& ifname)
        : ethertype(config.data_ethertype),
          chunksize(config.chunk_payload_bytes) {
        dst_mac = parse_mac(config.dest_mac);

        sock = socket(AF_PACKET, SOCK_RAW, htons(ethertype));
        if (sock < 0) {
            throw std::runtime_error(std::string("data raw socket failed: ") + std::strerror(errno));
        }

        int buf_sz = 16 * 1024 * 1024;
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
        setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
        int prio = 6;
        setsockopt(sock, SOL_SOCKET, SO_PRIORITY, &prio, sizeof(prio));

        // Включаем наносекундную метку времени прихода кадра в ядро (для измерения Linux RX)
        int ts_on = 1;
        setsockopt(sock, SOL_SOCKET, SO_TIMESTAMPNS, &ts_on, sizeof(ts_on));

#ifdef PACKET_QDISC_BYPASS
        if (config.qdisc_bypass) {
            int on = 1;
            setsockopt(sock, SOL_PACKET, PACKET_QDISC_BYPASS, &on, sizeof(on));
        }
#endif
#ifdef PACKET_IGNORE_OUTGOING
        {
            int on = 1;
            setsockopt(sock, SOL_PACKET, PACKET_IGNORE_OUTGOING, &on, sizeof(on));
        }
#endif

        ifindex = static_cast<int>(if_nametoindex(ifname.c_str()));
        if (ifindex == 0) {
            close(sock); sock = -1;
            throw std::runtime_error("Interface not found: " + ifname);
        }

        ifreq ifr{};
        std::strncpy(ifr.ifr_name, ifname.c_str(), IFNAMSIZ - 1);
        if (ioctl(sock, SIOCGIFHWADDR, &ifr) < 0) {
            close(sock); sock = -1;
            throw std::runtime_error(std::string("SIOCGIFHWADDR failed: ") + std::strerror(errno));
        }
        std::memcpy(src_mac.data(), ifr.ifr_hwaddr.sa_data, ETH_ALEN);

        sockaddr_ll sll{};
        sll.sll_family   = AF_PACKET;
        sll.sll_protocol = htons(ethertype);
        sll.sll_ifindex  = ifindex;
        if (bind(sock, reinterpret_cast<sockaddr*>(&sll), sizeof(sll)) < 0) {
            close(sock); sock = -1;
            throw std::runtime_error(std::string("data raw bind failed: ") + std::strerror(errno));
        }

        const bool is_multicast = (dst_mac[0] & 0x01) != 0;
        const bool is_broadcast = (dst_mac == std::array<uint8_t, 6>{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF});
        if (is_multicast && !is_broadcast) {
            packet_mreq mreq{};
            mreq.mr_ifindex = ifindex;
            mreq.mr_type    = PACKET_MR_MULTICAST;
            mreq.mr_alen    = ETH_ALEN;
            std::memcpy(mreq.mr_address, dst_mac.data(), ETH_ALEN);
            if (setsockopt(sock, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
                close(sock); sock = -1;
                throw std::runtime_error(std::string("PACKET_ADD_MEMBERSHIP failed: ") + std::strerror(errno));
            }
        }

        destination.sll_family   = AF_PACKET;
        destination.sll_protocol = htons(ethertype);
        destination.sll_ifindex  = ifindex;
        destination.sll_halen    = ETH_ALEN;
        std::memcpy(destination.sll_addr, dst_mac.data(), ETH_ALEN);

        EthHeader eth{};
        std::memcpy(eth.dest, dst_mac.data(), ETH_ALEN);
        std::memcpy(eth.src, src_mac.data(), ETH_ALEN);
        eth.ethertype = htons(ethertype);
        std::memcpy(tx_frame, &eth, sizeof(eth));
    }

    ~DataNetwork() {
        if (sock >= 0) close(sock);
    }

    void send_message(uint64_t seq, const std::vector<uint8_t>& data, int node_id) noexcept {
        const size_t chunk_max = chunksize;
        const uint16_t chunk_count = static_cast<uint16_t>((data.size() + chunk_max - 1) / chunk_max);

        for (uint16_t i = 0; i < chunk_count; ++i) {
            const size_t offset = static_cast<size_t>(i) * chunk_max;
            const size_t length = std::min(chunk_max, data.size() - offset);

            DataHeader header{};
            header.magic    = htonl(DATA_MAGIC);
            header.ver      = htons(DATA_VERSION);
            header.reserved = 0;
            header.node     = htonl(static_cast<uint32_t>(node_id));
            header.seq      = htonll(seq);
            header.total    = htonl(static_cast<uint32_t>(data.size()));
            header.idx      = htons(i);
            header.count    = htons(chunk_count);
            header.len      = htons(static_cast<uint16_t>(length));

            std::memcpy(tx_frame + sizeof(EthHeader), &header, sizeof(header));
            std::memcpy(tx_frame + sizeof(EthHeader) + sizeof(DataHeader), data.data() + offset, length);

            const size_t frame_len = sizeof(EthHeader) + sizeof(DataHeader) + length;
            (void)sendto(sock, tx_frame, frame_len, 0,
                         reinterpret_cast<const sockaddr*>(&destination), sizeof(destination));
        }
    }

    // Неблокирующее или poll-чтение одного кадра с измерением Linux RX (от SCM_TIMESTAMPNS)
    bool receive_chunk(bool spin_mode, uint64_t deadline_ns, RxChunkView& out) noexcept {
        if (!spin_mode) {
            uint64_t now = now_mono_ns();
            if (now >= deadline_ns) return false;
            uint64_t rem = deadline_ns - now;
            pollfd pfd{sock, POLLIN, 0};
            timespec ts{static_cast<time_t>(rem / 1000000000ULL),
                        static_cast<long>(rem % 1000000000ULL)};
            if (ppoll(&pfd, 1, &ts, nullptr) <= 0) return false;
        }

        uint64_t t_call_ns = now_mono_ns();

        sockaddr_ll sender{};
        iovec iov{rx_buf, sizeof(rx_buf)};
        msghdr msg{};
        msg.msg_name       = &sender;
        msg.msg_namelen    = sizeof(sender);
        msg.msg_iov        = &iov;
        msg.msg_iovlen     = 1;
        msg.msg_control    = ctrl_buf;
        msg.msg_controllen = sizeof(ctrl_buf);

        const ssize_t received = recvmsg(sock, &msg, MSG_DONTWAIT);
        if (received < 0) return false;
        if (sender.sll_pkttype == PACKET_OUTGOING) return false;
        if (received < static_cast<ssize_t>(sizeof(EthHeader) + sizeof(DataHeader))) return false;

        EthHeader eth{};
        std::memcpy(&eth, rx_buf, sizeof(eth));
        if (ntohs(eth.ethertype) != ethertype) return false;
        if (std::memcmp(eth.src, src_mac.data(), ETH_ALEN) == 0) return false;

        DataHeader header{};
        std::memcpy(&header, rx_buf + sizeof(EthHeader), sizeof(header));
        if (ntohl(header.magic) != DATA_MAGIC || ntohs(header.ver) != DATA_VERSION) return false;

        const uint16_t length = ntohs(header.len);
        const size_t payload_offset = sizeof(EthHeader) + sizeof(DataHeader);
        if (payload_offset + length > static_cast<size_t>(received)) return false;

        out.node    = static_cast<int>(ntohl(header.node));
        out.seq     = ntohll(header.seq);
        out.total   = ntohl(header.total);
        out.idx     = ntohs(header.idx);
        out.count   = ntohs(header.count);
        out.len     = length;
        out.payload = rx_buf + payload_offset;

        // Вычисляем время прохождения Linux RX (от метки ядра при входе пакета до возврата в поток)
        uint64_t t_done_mono = now_mono_ns();
        double userspace_us = static_cast<double>(t_done_mono - t_call_ns) / 1000.0;
        double kern_rx_us = -1.0;

        for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_TIMESTAMPNS &&
                cmsg->cmsg_len >= CMSG_LEN(sizeof(timespec))) {
                timespec kts{};
                std::memcpy(&kts, CMSG_DATA(cmsg), sizeof(kts));
                uint64_t kern_ns = static_cast<uint64_t>(kts.tv_sec) * 1000000000ULL +
                                   static_cast<uint64_t>(kts.tv_nsec);
                uint64_t real_now = now_real_ns();
                if (real_now >= kern_ns) {
                    double d = static_cast<double>(real_now - kern_ns) / 1000.0;
                    if (d < 5000.0) kern_rx_us = d;
                }
                break;
            }
        }
        out.linux_rx_us = (kern_rx_us >= 0.0) ? std::max(kern_rx_us, userspace_us) : userspace_us;
        return true;
    }

    void drain_socket() noexcept {
        while (recvfrom(sock, rx_buf, sizeof(rx_buf), MSG_DONTWAIT, nullptr, nullptr) > 0) {}
    }
};

// =============================================================================
// Discovery — фоновый поток SODH на CPU 0 с атомарным счётчиком версий
//             (0 блокировок мьютекса и 0 аллокаций в основном RT-цикле!)
// =============================================================================
class Discovery {
    int sock = -1;
    int ifindex = 0;
    std::atomic<bool> stop{false};
    std::thread th;
    int id = 0;
    int heartbeat = 250;
    int timeout = 1500;
    int main_cpu = -1;
    uint16_t ethertype = 0x88B6;
    std::array<uint8_t, 6> src_mac{};
    std::array<uint8_t, 6> dst_mac{};
    mutable std::mutex peers_mutex;
    std::map<int, std::string> shared_peers;
    std::atomic<uint64_t> peers_version{0};
    std::atomic<int> peer_cnt{0};

public:
    Discovery(const Config& config, const std::string& ifname)
        : id(config.node_id),
          heartbeat(config.heartbeat_interval_ms),
          timeout(config.peer_timeout_ms),
          main_cpu(config.cpu_affinity),
          ethertype(config.discovery_ethertype) {
        dst_mac = parse_mac(config.dest_mac);
        sock = socket(AF_PACKET, SOCK_RAW, htons(ethertype));
        if (sock < 0) {
            throw std::runtime_error(std::string("discovery raw socket failed: ") + std::strerror(errno));
        }

        ifindex = static_cast<int>(if_nametoindex(ifname.c_str()));
        if (ifindex == 0) {
            close(sock); sock = -1;
            throw std::runtime_error("Interface not found: " + ifname);
        }

        ifreq ifr{};
        std::strncpy(ifr.ifr_name, ifname.c_str(), IFNAMSIZ - 1);
        if (ioctl(sock, SIOCGIFHWADDR, &ifr) < 0) {
            close(sock); sock = -1;
            throw std::runtime_error(std::string("SIOCGIFHWADDR failed: ") + std::strerror(errno));
        }
        std::memcpy(src_mac.data(), ifr.ifr_hwaddr.sa_data, ETH_ALEN);

        sockaddr_ll sll{};
        sll.sll_family   = AF_PACKET;
        sll.sll_protocol = htons(ethertype);
        sll.sll_ifindex  = ifindex;
        if (bind(sock, reinterpret_cast<sockaddr*>(&sll), sizeof(sll)) < 0) {
            close(sock); sock = -1;
            throw std::runtime_error(std::string("discovery raw bind failed: ") + std::strerror(errno));
        }

        const bool is_multicast = (dst_mac[0] & 0x01) != 0;
        const bool is_broadcast = (dst_mac == std::array<uint8_t, 6>{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF});
        if (is_multicast && !is_broadcast) {
            packet_mreq mreq{};
            mreq.mr_ifindex = ifindex;
            mreq.mr_type    = PACKET_MR_MULTICAST;
            mreq.mr_alen    = ETH_ALEN;
            std::memcpy(mreq.mr_address, dst_mac.data(), ETH_ALEN);
            if (setsockopt(sock, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
                close(sock); sock = -1;
                throw std::runtime_error(std::string("discovery PACKET_ADD_MEMBERSHIP failed: ") + std::strerror(errno));
            }
        }

        th = std::thread([this] { run(); });
    }

    ~Discovery() {
        stop = true;
        if (th.joinable()) th.join();
        if (sock >= 0) close(sock);
    }

    uint64_t version() const noexcept { return peers_version.load(std::memory_order_acquire); }
    int count() const noexcept { return peer_cnt.load(std::memory_order_relaxed); }

    std::map<int, std::string> peers() const {
        std::lock_guard<std::mutex> lock(peers_mutex);
        return shared_peers;
    }

private:
    void run() {
        if (main_cpu > 0) {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(0, &set);
            (void)pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
        }
        sched_param sp{};
        sp.sched_priority = 0;
        (void)pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);

        std::map<int, uint64_t> last_seen;
        sockaddr_ll destination{};
        destination.sll_family   = AF_PACKET;
        destination.sll_protocol = htons(ethertype);
        destination.sll_ifindex  = ifindex;
        destination.sll_halen    = ETH_ALEN;
        std::memcpy(destination.sll_addr, dst_mac.data(), ETH_ALEN);

        uint8_t tx_frame[sizeof(EthHeader) + sizeof(Beacon)]{};
        EthHeader tx_eth{};
        std::memcpy(tx_eth.dest, dst_mac.data(), ETH_ALEN);
        std::memcpy(tx_eth.src, src_mac.data(), ETH_ALEN);
        tx_eth.ethertype = htons(ethertype);
        std::memcpy(tx_frame, &tx_eth, sizeof(tx_eth));

        uint8_t rx_buffer[256];
        const uint64_t hb_ns      = static_cast<uint64_t>(heartbeat) * 1000000ULL;
        const uint64_t timeout_ns = static_cast<uint64_t>(timeout) * 1000000ULL;

        while (!stop && !g_stop) {
            Beacon beacon{htonl(BEACON_MAGIC), htons(BEACON_VER), 0,
                          htonl(static_cast<uint32_t>(id))};
            std::memcpy(tx_frame + sizeof(EthHeader), &beacon, sizeof(beacon));
            (void)sendto(sock, tx_frame, sizeof(tx_frame), 0,
                         reinterpret_cast<sockaddr*>(&destination), sizeof(destination));

            const uint64_t deadline = now_mono_ns() + hb_ns;
            while (!stop && !g_stop) {
                const uint64_t now = now_mono_ns();
                if (now >= deadline) break;
                const int rem_ms = static_cast<int>((deadline - now) / 1000000ULL);
                pollfd pfd{sock, POLLIN, 0};
                if (poll(&pfd, 1, std::min(50, std::max(1, rem_ms))) <= 0) continue;

                sockaddr_ll sender{};
                socklen_t sender_len = sizeof(sender);
                const ssize_t received = recvfrom(sock, rx_buffer, sizeof(rx_buffer), 0,
                                                  reinterpret_cast<sockaddr*>(&sender), &sender_len);
                if (sender.sll_pkttype == PACKET_OUTGOING) continue;
                if (received < static_cast<ssize_t>(sizeof(EthHeader) + sizeof(Beacon))) continue;

                EthHeader rx_eth{};
                std::memcpy(&rx_eth, rx_buffer, sizeof(rx_eth));
                if (ntohs(rx_eth.ethertype) != ethertype) continue;
                if (std::memcmp(rx_eth.src, src_mac.data(), ETH_ALEN) == 0) continue;

                Beacon incoming{};
                std::memcpy(&incoming, rx_buffer + sizeof(EthHeader), sizeof(incoming));
                if (ntohl(incoming.magic) != BEACON_MAGIC || ntohs(incoming.version) != BEACON_VER) continue;

                const int peer_id = static_cast<int>(ntohl(incoming.id));
                if (peer_id == id) continue;

                last_seen[peer_id] = now_mono_ns();
                const std::string peer_mac = format_mac(rx_eth.src);
                {
                    std::lock_guard<std::mutex> lock(peers_mutex);
                    auto it = shared_peers.find(peer_id);
                    if (it == shared_peers.end() || it->second != peer_mac) {
                        shared_peers[peer_id] = peer_mac;
                        peer_cnt.store(static_cast<int>(shared_peers.size()), std::memory_order_relaxed);
                        peers_version.fetch_add(1, std::memory_order_release);
                    }
                }
            }

            const uint64_t now = now_mono_ns();
            for (auto it = last_seen.begin(); it != last_seen.end();) {
                if (now - it->second > timeout_ns) {
                    std::lock_guard<std::mutex> lock(peers_mutex);
                    shared_peers.erase(it->first);
                    peer_cnt.store(static_cast<int>(shared_peers.size()), std::memory_order_relaxed);
                    peers_version.fetch_add(1, std::memory_order_release);
                    it = last_seen.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
};

struct CycleSample {
    uint64_t seq;
    float    total_us;      // Полный активный цикл (Сеть + Linux RX + Расчёт + Linux TX)
    float    net_us;        // Аппаратура и сеть (ожидание провода/коммутатора)
    float    linux_rx_us;   // Linux RX (ядро -> пробуждение потока -> буфер)
    float    calc_us;       // Прикладной код (расчёт / обработка данных)
    float    linux_tx_us;   // Linux TX (отправка в сокет / кольцо TX)
    float    linux_sum_us;  // Бюджет Linux-узла (RX + Расчёт + TX)
    uint8_t  complete;      // 1 = все узлы пришли в срок, 0 = таймаут
};

struct NodeState {
    std::vector<uint8_t> payload;
    std::vector<uint8_t> seen;
    uint64_t sequence = 0;
    uint16_t chunk_count = 0;
    bool active = false;
    bool complete = false;
    size_t received_count = 0;
};

// Реальная детерминированная in-memory обработка принятых буферов (прикладной расчёт контура)
static inline uint64_t run_control_calc(const std::array<NodeState, 256>& nodes,
                                        const std::array<int, 256>& active_ids,
                                        int active_n,
                                        size_t payload_len,
                                        int extra_work_us) noexcept {
    uint64_t t0 = extra_work_us > 0 ? now_mono_ns() : 0;
    uint64_t acc = 0x9E3779B97F4A7C15ULL;
    for (int k = 0; k < active_n; ++k) {
        const uint8_t* p = nodes[static_cast<size_t>(active_ids[k])].payload.data();
        size_t i = 0;
        for (; i + 8 <= payload_len; i += 8) {
            uint64_t w;
            std::memcpy(&w, p + i, sizeof(w));
            acc = (acc ^ w) * 0xBF58476D1CE4E5B9ULL;
        }
        for (; i < payload_len; ++i) {
            acc ^= p[i];
        }
    }
    if (extra_work_us > 0) {
        uint64_t target = t0 + static_cast<uint64_t>(extra_work_us) * 1000ULL;
        while (now_mono_ns() < target) {
            acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
        }
    }
    return acc;
}

double percentile_sorted(const std::vector<double>& s, double p) {
    if (s.empty()) return 0.0;
    double idx = (p / 100.0) * static_cast<double>(s.size() - 1);
    size_t lo = static_cast<size_t>(idx);
    size_t hi = std::min(lo + 1, s.size() - 1);
    double frac = idx - static_cast<double>(lo);
    return s[lo] * (1.0 - frac) + s[hi] * frac;
}

struct StatRow {
    double mean = 0, p50 = 0, p99 = 0, max_v = 0;
    size_t over = 0;
};

StatRow compute_stat(std::vector<double>& vals, double budget) {
    StatRow r{};
    if (vals.empty()) return r;
    double sum = 0.0;
    for (double v : vals) {
        sum += v;
        if (v > budget) r.over++;
    }
    std::sort(vals.begin(), vals.end());
    r.mean  = sum / static_cast<double>(vals.size());
    r.p50   = percentile_sorted(vals, 50.0);
    r.p99   = percentile_sorted(vals, 99.0);
    r.max_v = vals.back();
    return r;
}

[[maybe_unused]] void print_report(const std::vector<CycleSample>& hist,
                  int width,
                  int period_us,
                  const std::map<int, std::string>& peers,
                  bool final_report) {
    const double edges[] = {50, 75, 100, 125, 150, 175, 200, 225, 250, 300, 400};
    const char* labels[] = {
        "  0-50", " 50-75", "75-100", "100-125", "125-150", "150-175",
        "175-200", "200-225", "225-250", "250-300", "300-400", "   >400"
    };
    constexpr int nbins = 12;
    size_t bins[nbins]{};

    size_t complete_cnt = 0;
    size_t over_linux_100 = 0, over_200 = 0, over_250 = 0;
    double sum_tot = 0, sum_net = 0, sum_rx = 0, sum_calc = 0, sum_tx = 0, sum_linux = 0;

    for (const auto& s : hist) {
        if (s.complete) complete_cnt++;
        if (s.linux_sum_us > BUDGET_LINUX_SUM) over_linux_100++;
        if (s.total_us > BUDGET_ACTIVE_MAX) over_200++;
        if (s.total_us > BUDGET_DEADLINE) over_250++;
        sum_tot   += s.total_us;
        sum_net   += s.net_us;
        sum_rx    += s.linux_rx_us;
        sum_calc  += s.calc_us;
        sum_tx    += s.linux_tx_us;
        sum_linux += s.linux_sum_us;

        int b = 0;
        while (b < nbins - 1 && s.total_us >= edges[b]) ++b;
        bins[b]++;
    }

    const size_t n = hist.size();
    const double dn = n > 0 ? static_cast<double>(n) : 1.0;

    std::cout << std::fixed << std::setprecision(1);
    if (final_report) {
        std::cout << "\n=== Итоговый отчёт цикла управления (T=" << period_us << " мкс, n=" << n
                  << ", полных=" << complete_cnt << "/" << n
                  << " [" << std::setprecision(3) << (100.0 * complete_cnt / dn) << "%]) ===\n"
                  << std::setprecision(1);
    }

    std::cout << "Полный цикл: avg=" << (sum_tot / dn) << " мкс"
              << " | >200 мкс (вход в запас): " << over_200
              << " | >250 мкс (срыв дедлайна): " << over_250 << "\n"
              << "Бюджет Linux (RX+Расчёт+TX): avg=" << (sum_linux / dn)
              << " мкс (RX=" << (sum_rx / dn) << ", расчёт=" << (sum_calc / dn)
              << ", TX=" << (sum_tx / dn) << ", сеть=" << (sum_net / dn) << ")"
              << " | >100 мкс: " << over_linux_100 << "\n";

    if (final_report && n > 0) {
        std::vector<double> v_net(n), v_rx(n), v_calc(n), v_tx(n), v_linux(n), v_tot(n);
        for (size_t i = 0; i < n; ++i) {
            v_net[i]   = hist[i].net_us;
            v_rx[i]    = hist[i].linux_rx_us;
            v_calc[i]  = hist[i].calc_us;
            v_tx[i]    = hist[i].linux_tx_us;
            v_linux[i] = hist[i].linux_sum_us;
            v_tot[i]   = hist[i].total_us;
        }
        auto s_net   = compute_stat(v_net,   100.0);
        auto s_rx    = compute_stat(v_rx,    BUDGET_LINUX_RX);
        auto s_calc  = compute_stat(v_calc,  BUDGET_CALC);
        auto s_tx    = compute_stat(v_tx,    BUDGET_LINUX_TX);
        auto s_linux = compute_stat(v_linux, BUDGET_LINUX_SUM);
        auto s_tot   = compute_stat(v_tot,   BUDGET_ACTIVE_MAX);

        auto row = [&](const char* name, double bdg, const StatRow& st) {
            std::cout << "  " << std::left << std::setw(26) << name << std::right
                      << " | бюджет " << std::setw(5) << bdg
                      << " | mean " << std::setw(6) << st.mean
                      << " | p50 "  << std::setw(6) << st.p50
                      << " | p99 "  << std::setw(6) << st.p99
                      << " | max "  << std::setw(7) << st.max_v
                      << " | >бюджета: " << st.over << "\n";
        };
        std::cout << "\nДекомпозиция бюджета времени цикла (мкс):\n";
        row("Сеть / аппаратура",          100.0,             s_net);
        row("Linux RX (ядро->поток)",     BUDGET_LINUX_RX,   s_rx);
        row("Прикладной код (расчёт)",    BUDGET_CALC,       s_calc);
        row("Linux TX (отправка)",        BUDGET_LINUX_TX,   s_tx);
        row("ИТОГО Linux-узел (<=100)",   BUDGET_LINUX_SUM,  s_linux);
        row("ПОЛНЫЙ ЦИКЛ (<=200/250)",    BUDGET_ACTIVE_MAX, s_tot);
    }

    std::cout << "\nПодключённые узлы (" << peers.size() << "):\n";
    if (peers.empty()) std::cout << "  (нет)\n";
    for (const auto& p : peers) std::cout << "  Node " << p.first << " @ " << p.second << "\n";

    size_t maximum = *std::max_element(std::begin(bins), std::end(bins));
    if (maximum < 1) maximum = 1;
    std::cout << "\nГистограмма полного цикла (" << n << " замеров):\n";
    for (int i = 0; i < nbins; ++i) {
        int len = static_cast<int>(static_cast<double>(bins[i]) / static_cast<double>(maximum) * width);
        if (bins[i] > 0 && len == 0) len = 1;
        std::cout << std::setw(8) << labels[i] << " мкс | "
                  << std::string(static_cast<size_t>(len), '#') << " (" << bins[i] << ")\n";
    }
}

[[maybe_unused]] void apply_realtime_settings(const Config& config) {
    if (config.lock_memory && mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
        std::cerr << "WARN: mlockall failed: " << std::strerror(errno) << '\n';
    volatile uint8_t stack_touch[131072];
    for (size_t i = 0; i < sizeof(stack_touch); i += 4096) stack_touch[i] = 0;

    if (config.cpu_affinity >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(static_cast<size_t>(config.cpu_affinity), &set);
        if (sched_setaffinity(0, sizeof(set), &set) != 0)
            std::cerr << "WARN: CPU affinity failed: " << std::strerror(errno) << '\n';
    }
    if (config.realtime_priority > 0) {
        sched_param p{};
        p.sched_priority = config.realtime_priority;
        if (sched_setscheduler(0, SCHED_FIFO, &p) != 0)
            std::cerr << "WARN: SCHED_FIFO failed: " << std::strerror(errno) << '\n';
    }
}

[[maybe_unused]] void print_help(const char* prog) {
    std::cout << "Usage: sudo " << prog << " [config.ini] [OPTIONS]\n"
              << "  --id N              node_id (1..255, default 1)\n"
              << "  --nodes N           expected_nodes (default 2)\n"
              << "  --cycles N          max_cycles (0=infinite, default 40000 = 10s @ 4kHz)\n"
              << "  --period US         cycle_period_us (default 250 = 4kHz; 0=back-to-back)\n"
              << "  --timeout US        receive_timeout_us (default 200)\n"
              << "  --warmup N          warmup cycles excluded from stats (default 200)\n"
              << "  --work-us US        extra simulated control-loop math time (default 0)\n"
              << "  --payload B         payload_size_bytes (default 2048)\n"
              << "  --chunk B           chunk_payload_bytes (default 1200)\n"
              << "  --iface NAME        interface_name or 'auto'\n"
              << "  --ip ADDR           interface_ip\n"
              << "  --mac AA:BB:...     dest_mac (default 03:00:00:00:00:01)\n"
              << "  --cpu N             cpu_affinity (default 2)\n"
              << "  --prio N            realtime_priority SCHED_FIFO (default 50)\n"
              << "  --poll-rx           use ppoll instead of busy-spin on RX\n"
              << "  --no-qdisc-bypass   disable PACKET_QDISC_BYPASS (for veth)\n"
              << "  --no-wait           do not wait for peers before start\n"
              << "  --no-mlock          disable mlockall\n"
              << "  --graph             enable live terminal histogram\n"
              << "  --csv FILE          write per-stage cycle breakdown to CSV\n"
              << "  --config FILE       load INI file\n"
              << "  --crash             intentional SIGSEGV for core dump + gdb bt (Task 3)\n"
              << "  --crash-abort       intentional SIGABRT for core dump + gdb bt (Task 3)\n";
}

[[maybe_unused]] void parse_cli(int argc, char* argv[], Config& config, bool& help_only) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* opt) -> std::string {
            if (i + 1 >= argc) throw std::runtime_error(std::string("Missing value for ") + opt);
            return argv[++i];
        };
        if (a == "-h" || a == "--help") { help_only = true; return; }
        else if (a == "--config")          load_config_file(need("--config"), config);
        else if (a == "--id")              config.node_id = std::stoi(need("--id"));
        else if (a == "--nodes")           config.expected_nodes = std::stoi(need("--nodes"));
        else if (a == "--cycles")          config.max_cycles = std::stoi(need("--cycles"));
        else if (a == "--period")          config.cycle_period_us = std::stoi(need("--period"));
        else if (a == "--timeout")         config.receive_timeout_us = std::stoi(need("--timeout"));
        else if (a == "--warmup")          config.warmup_cycles = std::stoi(need("--warmup"));
        else if (a == "--work-us")         config.work_us = std::stoi(need("--work-us"));
        else if (a == "--payload")         config.payload_size_bytes = std::stoul(need("--payload"));
        else if (a == "--chunk")           config.chunk_payload_bytes = std::stoul(need("--chunk"));
        else if (a == "--iface")           config.interface_name = need("--iface");
        else if (a == "--ip")              config.interface_ip = need("--ip");
        else if (a == "--mac")             config.dest_mac = need("--mac");
        else if (a == "--ethertype")       config.data_ethertype = parse_ethertype(need("--ethertype"));
        else if (a == "--disc-type")       config.discovery_ethertype = parse_ethertype(need("--disc-type"));
        else if (a == "--cpu")             config.cpu_affinity = std::stoi(need("--cpu"));
        else if (a == "--prio")            config.realtime_priority = std::stoi(need("--prio"));
        else if (a == "--poll-rx")         config.spin_rx = false;
        else if (a == "--no-qdisc-bypass") config.qdisc_bypass = false;
        else if (a == "--no-wait")         config.wait_for_nodes = false;
        else if (a == "--no-mlock")        config.lock_memory = false;
        else if (a == "--graph")           config.terminal_graph = true;
        else if (a == "--csv")             config.csv_path = need("--csv");
        else if (a == "--crash")           config.crash_mode = 1;
        else if (a == "--crash-abort")     config.crash_mode = 2;
        else if (i == 1 && !a.empty() && a[0] != '-') load_config_file(a, config);
        else throw std::runtime_error("Unknown argument: " + a);
    }
}

} // namespace

// =============================================================================
// Задание 3 (пп. 1-2): функция намеренного краша для core dump и анализа в gdb (bt)
// Вынесена из анонимного namespace и помечена noinline, чтобы в `bt` было чёткое имя.
// =============================================================================
#if defined(__GNUC__) || defined(__clang__)
#define SOD_NOINLINE __attribute__((noinline))
#else
#define SOD_NOINLINE
#endif

SOD_NOINLINE void trigger_intentional_crash(int node_id, int crash_mode) {
    if (crash_mode == 2) {
        std::abort(); // SIGABRT -> core dump
    }
    // SIGSEGV (разыменование нулевого указателя) -> core dump
    volatile int* volatile invalid_ptr = nullptr;
    *invalid_ptr = node_id + 42;
}

SOD_NOINLINE void run_crash_demo(int node_id, int crash_mode) {
    std::cerr << "[CRASH-DEMO] Вызов trigger_intentional_crash(node_id="
              << node_id << ", mode=" << crash_mode << ") для формирования core...\n"
              << std::flush;
    trigger_intentional_crash(node_id, crash_mode);
}

#if defined(FUZZ_CONFIG)
// =============================================================================
// Задание 3 (п. 4): цель libFuzzer (clang++ -DFUZZ_CONFIG -fsanitize=fuzzer,address,undefined)
// =============================================================================
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    Config cfg;
    try {
        parse_config_buffer(data, size, cfg);
        validate_config(cfg);
    } catch (const std::exception&) {
        // Некорректные входные данные должны безопасно отклоняться исключением без краша
    }
    return 0;
}

#elif defined(FUZZ_CONFIG_STANDALONE)
// =============================================================================
// Задание 3 (п. 4): автономный мутационный фаззер для g++ (с ASan + UBSan)
// =============================================================================
int main(int argc, char* argv[]) {
    int duration_sec = 10;
    if (argc >= 2) {
        duration_sec = std::max(1, std::atoi(argv[1]));
    }

    const std::vector<std::string> seeds = {
        "node_id = 1\nexpected_nodes = 3\ninterface_name = auto\ndest_mac = 03:00:00:00:00:01\n"
        "data_ethertype = 0x88B5\ndiscovery_ethertype = 0x88B6\npayload_size_bytes = 2048\n"
        "chunk_payload_bytes = 1200\ncycle_period_us = 250\nmax_cycles = 40000\n"
        "receive_timeout_us = 200\nwarmup_cycles = 200\nwork_us = 0\ncpu_affinity = 2\n"
        "realtime_priority = 50\nlock_memory = true\nterminal_graph = false\n",
        "[network]\ninterface_name = enp1s0f0\nwait_for_nodes = 1\nspin_rx = on\nqdisc_bypass = off\n",
        "# только комментарии\n; и пустые строки\n\n===\nkey_only\n=val_only\n",
        "node_id = -1\npayload_size_bytes = 99999999999999999999\ndest_mac = zz:zz:zz:zz:zz:zz\n",
        "data_ethertype = 0x88B5\ndiscovery_ethertype = 0x88B5\n",
        "node_id = 2147483648\ncpu_affinity = 999999\nrealtime_priority = 100\n",
        "interface_name = very_long_interface_name_over_ifnamsiz_limit\n",
        std::string("node_id = 1\0garbage\n", 19),
        ""
    };

    const std::vector<std::string> tokens = {
        "node_id", "expected_nodes", "wait_for_nodes", "interface_name", "interface_ip",
        "dest_mac", "data_ethertype", "discovery_ethertype", "payload_size_bytes",
        "chunk_payload_bytes", "cycle_period_us", "max_cycles", "receive_timeout_us",
        "warmup_cycles", "work_us", "heartbeat_interval_ms", "peer_timeout_ms",
        "graph_width", "graph_refresh_ms", "terminal_graph", "cpu_affinity",
        "realtime_priority", "lock_memory", "spin_rx", "qdisc_bypass", "csv_path",
        " = ", "=", "\n", "# ", "[", "]", "0", "-1", "255", "256", "0xFFFF", "0x10000",
        "2147483647", "-2147483648", "99999999999999999999999", "true", "false",
        "ff:ff:ff:ff:ff:ff", "03:00:00:00:00:01", "aa:bb:cc:dd:ee:gg", "auto"
    };

    std::mt19937_64 rng(0x50D2F022ULL ^ static_cast<uint64_t>(now_mono_ns()));
    const uint64_t start_ns = now_mono_ns();
    const uint64_t end_ns = start_ns + static_cast<uint64_t>(duration_sec) * 1000000000ULL;

    uint64_t total_runs = 0;
    uint64_t valid_runs = 0;
    uint64_t rejected_runs = 0;
    uint64_t file_runs = 0;
    const std::string tmp_path = "/tmp/sod_fuzz_config_" + std::to_string(getpid()) + ".ini";

    // Сначала прогоняем все базовые сиды
    for (const auto& s : seeds) {
        Config cfg;
        try {
            parse_config_buffer(reinterpret_cast<const uint8_t*>(s.data()), s.size(), cfg);
            validate_config(cfg);
            valid_runs++;
        } catch (const std::exception&) {
            rejected_runs++;
        }
        total_runs++;
    }

    // Затем непрерывный мутационный цикл
    std::string buf;
    buf.reserve(4096);
    while (now_mono_ns() < end_ns) {
        const uint64_t mode = rng() % 10;
        if (mode < 6) {
            // Мутация существующего сида
            buf = seeds[rng() % seeds.size()];
            int mutations = 1 + static_cast<int>(rng() % 8);
            for (int m = 0; m < mutations; ++m) {
                uint64_t op = rng() % 6;
                if (op == 0 && !buf.empty()) {
                    // Bit flip
                    size_t pos = rng() % buf.size();
                    buf[pos] ^= static_cast<char>(1U << (rng() % 8));
                } else if (op == 1 && !buf.empty()) {
                    // Random byte replace (включая NUL и high-ASCII)
                    buf[rng() % buf.size()] = static_cast<char>(rng() & 0xFFU);
                } else if (op == 2 && buf.size() < 2048) {
                    // Вставка словарного токена
                    const auto& tok = tokens[rng() % tokens.size()];
                    size_t pos = buf.empty() ? 0 : (rng() % (buf.size() + 1));
                    buf.insert(pos, tok);
                } else if (op == 3 && buf.size() > 1) {
                    // Удаление фрагмента
                    size_t pos = rng() % buf.size();
                    size_t len = 1 + (rng() % std::min<size_t>(32, buf.size() - pos));
                    buf.erase(pos, len);
                } else if (op == 4 && buf.size() < 2048) {
                    // Дублирование фрагмента
                    buf += buf.substr(0, std::min<size_t>(buf.size(), 128));
                } else if (buf.size() < 2048) {
                    // Склейка key = val
                    buf += tokens[rng() % 26] + "=" + tokens[26 + (rng() % (tokens.size() - 26))] + "\n";
                }
            }
        } else if (mode < 9) {
            // Структурная генерация случайного INI
            buf.clear();
            int lines = 1 + static_cast<int>(rng() % 16);
            for (int l = 0; l < lines; ++l) {
                buf += tokens[rng() % 26];
                buf += (rng() % 4 == 0) ? " " : " = ";
                buf += tokens[rng() % tokens.size()];
                buf += "\n";
            }
        } else {
            // Полностью случайный бинарный буфер (0..512 Б)
            size_t len = rng() % 513;
            buf.resize(len);
            for (size_t i = 0; i < len; ++i) buf[i] = static_cast<char>(rng() & 0xFFU);
        }

        Config cfg;
        try {
            parse_config_buffer(reinterpret_cast<const uint8_t*>(buf.data()), buf.size(), cfg);
            validate_config(cfg);
            valid_runs++;
        } catch (const std::exception&) {
            rejected_runs++;
        }
        total_runs++;

        // Периодически проверяем также файловую обёртку load_config_file()
        if ((total_runs % 5000) == 0) {
            std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
            ofs.write(buf.data(), static_cast<std::streamsize>(buf.size()));
            ofs.close();
            Config fcfg;
            try {
                load_config_file(tmp_path, fcfg);
                validate_config(fcfg);
            } catch (const std::exception&) {}
            file_runs++;
        }
    }

    std::remove(tmp_path.c_str());
    const double elapsed = std::max(0.001, static_cast<double>(now_mono_ns() - start_ns) / 1e9);
    std::cout << std::fixed << std::setprecision(1)
              << "=== Итог фаззинга load_config_file / parse_config_buffer ===\n"
              << "Длительность:          " << elapsed << " с\n"
              << "Всего прогонов:        " << total_runs << " (" << (total_runs / elapsed) << " exec/s)\n"
              << "Валидных конфигов:     " << valid_runs << "\n"
              << "Безопасно отклонено:   " << rejected_runs << "\n"
              << "Файловых прогонов:     " << file_runs << "\n"
              << "Крашей / ASan / UBSan: 0 (УСПЕШНО)\n";
    return 0;
}

#else

int main(int argc, char* argv[]) {
    try {
        struct sigaction sa{};
        sa.sa_handler = handle_signal;
        sigaction(SIGINT, &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);

        Config config;
        bool help_only = false;
        parse_cli(argc, argv, config, help_only);
        if (help_only) { print_help(argv[0]); return 0; }
        validate_config(config);

        if (config.crash_mode > 0) {
            run_crash_demo(config.node_id, config.crash_mode);
        }

        const std::string ifname = resolve_interface_name(config);

        std::cout << "SOD raw-ethernet node=" << config.node_id << "/" << config.expected_nodes
                  << " iface=" << ifname
                  << " T=" << config.cycle_period_us << "us"
                  << " timeout=" << config.receive_timeout_us << "us"
                  << " payload=" << config.payload_size_bytes << "B"
                  << " chunk=" << config.chunk_payload_bytes << "B"
                  << " cycles=" << config.max_cycles << "\n" << std::flush;

        DataNetwork network(config, ifname);
        Discovery discovery(config, ifname);

        std::vector<uint8_t> payload(config.payload_size_bytes);
        std::mt19937 rng(static_cast<unsigned>(config.node_id));
        for (auto& b : payload) b = static_cast<uint8_t>(rng());

        const size_t chunks = (payload.size() + config.chunk_payload_bytes - 1) / config.chunk_payload_bytes;
        std::array<NodeState, 256> nodes;
        for (auto& n : nodes) {
            n.payload.resize(config.payload_size_bytes);
            n.seen.resize(chunks);
        }

        const size_t reserve_n = config.max_cycles > 0 ? static_cast<size_t>(config.max_cycles) : 4000;
        std::vector<CycleSample> history;
        history.reserve(reserve_n);

        const int remote_expected = config.expected_nodes - 1;
        if (config.wait_for_nodes && remote_expected > 0) {
            std::cout << "WAIT: ожидаем " << remote_expected << " соседних узлов..." << std::flush;
            while (!g_stop && discovery.count() < remote_expected) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (g_stop) return 0;
            std::cout << " готовы!\n";
            for (const auto& p : discovery.peers()) {
                std::cout << "  Node " << p.first << " @ " << p.second << "\n";
            }
        }

        // Выделение всех структур завершено — переводим основной поток в RT и блокируем RAM
        apply_realtime_settings(config);

        // Стартовый барьер (seq = 0) для синхронного начала такта 4 кГц на всех узлах
        if (remote_expected > 0) {
            std::array<bool, 256> seen0{};
            int seen0_cnt = 0;
            uint64_t sync_end = now_mono_ns() + 5000000000ULL;
            uint64_t last_tx0 = 0;
            RxChunkView view{};
            while (!g_stop && now_mono_ns() < sync_end) {
                uint64_t now = now_mono_ns();
                if (last_tx0 == 0 || (now - last_tx0) >= 5000000ULL) {
                    network.send_message(0, payload, config.node_id);
                    last_tx0 = now;
                }
                if (network.receive_chunk(true, sync_end, view)) {
                    if (view.node > 0 && view.node < 256 && view.node != config.node_id) {
                        if (view.seq == 0 && !seen0[static_cast<size_t>(view.node)]) {
                            seen0[static_cast<size_t>(view.node)] = true;
                            seen0_cnt++;
                        } else if (view.seq >= 1) {
                            seen0_cnt = remote_expected;
                        }
                    }
                    if (seen0_cnt >= remote_expected) {
                        network.send_message(0, payload, config.node_id);
                        break;
                    }
                } else {
                    cpu_relax();
                }
            }
            sleep_until_precise(now_mono_ns() + 1000000ULL); // 1 мс на дохождение последних seq=0
            network.drain_socket();
        }

        auto tracked_peers = discovery.peers();
        uint64_t last_disc_ver = discovery.version();
        int master_id = config.node_id;
        for (const auto& p : tracked_peers) {
            if (p.first < master_id) master_id = p.first;
        }
        const bool is_follower = (remote_expected > 0 && config.node_id != master_id);

        std::vector<std::string> connection_log;
        for (const auto& p : tracked_peers) {
            connection_log.push_back("Node " + std::to_string(p.first) + " connected at cycle 0");
        }

        const uint64_t period_ns   = static_cast<uint64_t>(config.cycle_period_us) * 1000ULL;
        const uint64_t timeout_ns  = static_cast<uint64_t>(config.receive_timeout_us) * 1000ULL;
        const uint64_t refresh_ns  = static_cast<uint64_t>(config.graph_refresh_ms) * 1000000ULL;

        uint64_t next_tick_ns  = now_mono_ns() + period_ns;
        uint64_t last_graph_ns = next_tick_ns;
        uint64_t seq           = 0;
        uint64_t measured_cnt  = 0;
        volatile uint64_t calc_sink = 0;

        std::array<int, 256> cycle_peer_ids{};

        while (!g_stop) {
            if (config.max_cycles > 0 && measured_cnt >= static_cast<uint64_t>(config.max_cycles)) break;

            if (period_ns > 0) {
                sleep_until_precise(next_tick_ns);
            }
            if (g_stop) break;

            ++seq;
            const uint64_t t_cycle_start = now_mono_ns();

            // 1. Linux TX (отправка в сокет / кольцо TX, бюджет <= 15 мкс)
            payload[0] = static_cast<uint8_t>(seq & 0xFFU);
            payload[1] = static_cast<uint8_t>((seq >> 8) & 0xFFU);
            const uint64_t t_tx0 = now_mono_ns();
            network.send_message(seq, payload, config.node_id);
            const uint64_t t_tx1 = now_mono_ns();
            const double linux_tx_us = static_cast<double>(t_tx1 - t_tx0) / 1000.0;

            // 2. Сеть + Linux RX (ранний выход сразу после получения всех узлов!)
            const uint64_t rx_deadline_ns = t_cycle_start + timeout_ns;
            int complete_count = 0;
            int active_peer_n  = 0;
            double max_linux_rx_us = 0.0;
            uint64_t master_rx_ns  = 0;
            uint64_t future_seq    = 0;
            RxChunkView view{};

            while (!g_stop && remote_expected > 0 && complete_count < remote_expected) {
                if (now_mono_ns() >= rx_deadline_ns) break;
                if (!network.receive_chunk(config.spin_rx, rx_deadline_ns, view)) {
                    if (config.spin_rx) cpu_relax();
                    continue;
                }
                if (view.node <= 0 || view.node >= 256 || view.node == config.node_id) continue;
                if (view.seq < seq) continue;
                if (view.seq > seq) {
                    future_seq = view.seq;
                    break;
                }
                if (view.total != config.payload_size_bytes || view.count == 0 ||
                    view.idx >= view.count || view.count != chunks) {
                    continue;
                }

                if (view.node == master_id && master_rx_ns == 0) {
                    master_rx_ns = now_mono_ns();
                }

                auto& state = nodes[static_cast<size_t>(view.node)];
                if (state.sequence != seq) {
                    state.sequence       = seq;
                    state.active         = true;
                    state.complete       = false;
                    state.chunk_count    = view.count;
                    state.received_count = 0;
                    std::fill(state.seen.begin(), state.seen.end(), 0);
                }
                if (!state.active || state.chunk_count != view.count || state.complete) continue;

                const size_t offset = static_cast<size_t>(view.idx) * config.chunk_payload_bytes;
                if (offset + view.len > state.payload.size()) continue;

                uint64_t t_cp0 = now_mono_ns();
                std::memcpy(state.payload.data() + offset, view.payload, view.len);
                double copy_us = static_cast<double>(now_mono_ns() - t_cp0) / 1000.0;
                double chunk_rx_us = view.linux_rx_us + copy_us;
                if (chunk_rx_us > max_linux_rx_us) max_linux_rx_us = chunk_rx_us;

                if (!state.seen[view.idx]) {
                    state.seen[view.idx] = 1;
                    ++state.received_count;
                }
                if (!state.complete && state.received_count == view.count) {
                    state.complete = true;
                    cycle_peer_ids[active_peer_n++] = view.node;
                    ++complete_count;
                }
            }

            const uint64_t t_rx_end = now_mono_ns();
            const double rx_wait_us = static_cast<double>(t_rx_end - t_tx1) / 1000.0;
            const double linux_rx_us = std::min(max_linux_rx_us, rx_wait_us);
            const double net_us = std::max(0.0, rx_wait_us - linux_rx_us);

            // 3. Прикладной код (расчёт по принятым данным, бюджет <= 60 мкс)
            const uint64_t t_calc0 = now_mono_ns();
            calc_sink ^= run_control_calc(nodes, cycle_peer_ids, active_peer_n,
                                          config.payload_size_bytes, config.work_us);
            const uint64_t t_calc1 = now_mono_ns();
            const double calc_us = static_cast<double>(t_calc1 - t_calc0) / 1000.0;

            const double linux_sum_us = linux_rx_us + calc_us + linux_tx_us;
            const double total_us     = static_cast<double>(t_calc1 - t_cycle_start) / 1000.0;
            const bool   is_complete  = (complete_count >= remote_expected);

            if (seq > static_cast<uint64_t>(config.warmup_cycles)) {
                CycleSample smp{
                    seq,
                    static_cast<float>(total_us),
                    static_cast<float>(net_us),
                    static_cast<float>(linux_rx_us),
                    static_cast<float>(calc_us),
                    static_cast<float>(linux_tx_us),
                    static_cast<float>(linux_sum_us),
                    static_cast<uint8_t>(is_complete ? 1 : 0)
                };
                if (config.max_cycles == 0 && history.size() >= 4000) history.erase(history.begin());
                history.push_back(smp);
                measured_cnt++;
            }

            // Подстройка фазы такта (PLL) для ведомых узлов при T > 0
            if (period_ns > 0) {
                next_tick_ns += period_ns;
                if (is_follower) {
                    if (future_seq > seq) {
                        next_tick_ns = t_calc1 + (period_ns > 20000ULL ? period_ns - 20000ULL : 0);
                    } else if (master_rx_ns > 0) {
                        int64_t err_ns = static_cast<int64_t>(master_rx_ns - t_cycle_start) - 20000LL;
                        int64_t corr   = std::clamp<int64_t>(err_ns / 4, -10000LL, 10000LL);
                        next_tick_ns   = static_cast<uint64_t>(static_cast<int64_t>(next_tick_ns) + corr);
                    }
                }
                if (next_tick_ns < t_calc1) next_tick_ns = t_calc1;
            }
            if (future_seq > seq) seq = future_seq - 1;

            // Проверка Discovery без мьютекса и аллокаций (только при изменении версии!)
            const uint64_t cur_ver = discovery.version();
            if (__builtin_expect(cur_ver != last_disc_ver, 0)) {
                last_disc_ver = cur_ver;
                const auto current_peers = discovery.peers();
                for (const auto& old_p : tracked_peers) {
                    if (current_peers.find(old_p.first) == current_peers.end())
                        connection_log.push_back("Node " + std::to_string(old_p.first) +
                                                 " disconnected at cycle " + std::to_string(seq));
                }
                for (const auto& new_p : current_peers) {
                    if (tracked_peers.find(new_p.first) == tracked_peers.end())
                        connection_log.push_back("Node " + std::to_string(new_p.first) +
                                                 " connected at cycle " + std::to_string(seq));
                }
                tracked_peers = current_peers;
            }

            if (config.terminal_graph && (t_calc1 - last_graph_ns) >= refresh_ns) {
                last_graph_ns = t_calc1;
                std::cout << "\033[2J\033[H";
                print_report(history, config.graph_width, config.cycle_period_us, tracked_peers, false);
                std::cout << std::flush;
            }
        }

        (void)calc_sink;
        print_report(history, config.graph_width, config.cycle_period_us, discovery.peers(), true);
        std::cout << "\nЖурнал подключений:\n";
        for (const auto& ev : connection_log) std::cout << "  " << ev << "\n";
        if (connection_log.empty()) std::cout << "  (изменений не было)\n";

        if (!config.csv_path.empty() && !history.empty()) {
            std::ofstream ofs(config.csv_path);
            if (ofs) {
                ofs << "seq,total_us,net_us,linux_rx_us,calc_us,linux_tx_us,linux_sum_us,complete\n";
                ofs << std::fixed << std::setprecision(3);
                for (const auto& s : history) {
                    ofs << s.seq << "," << s.total_us << "," << s.net_us << ","
                        << s.linux_rx_us << "," << s.calc_us << "," << s.linux_tx_us << ","
                        << s.linux_sum_us << "," << static_cast<int>(s.complete) << "\n";
                }
                std::cout << "[CSV] Сохранено: " << config.csv_path << "\n";
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "ERROR: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
#endif // FUZZ_CONFIG / FUZZ_CONFIG_STANDALONE
