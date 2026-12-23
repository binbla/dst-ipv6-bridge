#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <deque>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define FD_SETSIZE 1024
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
using socket_t = SOCKET;
using addrlen_t = int;
constexpr socket_t invalid_socket = INVALID_SOCKET;
static void close_socket(socket_t s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
using socket_t = int;
using addrlen_t = socklen_t;
constexpr socket_t invalid_socket = -1;
static void close_socket(socket_t s) { close(s); }
#endif

#ifndef APP_ROLE
#define APP_ROLE "client"
#endif

using clock_type = std::chrono::steady_clock;
static std::atomic<bool> running{true};
static std::atomic<int> active_tcp_connections{0};
static int selected_log_level = 4;
static int socket_buffer_size = 1024 * 1024;
static std::mutex output_mutex;
static void say(const std::string &message) { if (selected_log_level < 4) return; std::lock_guard<std::mutex> lock(output_mutex); std::cout << message << std::endl; }
static void stop_signal(int) { running = false; }

static void apply_socket_buffer(socket_t sock) {
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&socket_buffer_size), sizeof(socket_buffer_size));
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&socket_buffer_size), sizeof(socket_buffer_size));
}

struct Address {
    sockaddr_storage storage{};
    addrlen_t length{};
    int family() const { return storage.ss_family; }
    const sockaddr *data() const { return reinterpret_cast<const sockaddr *>(&storage); }
    sockaddr *data() { return reinterpret_cast<sockaddr *>(&storage); }
};

static std::string error_text() {
#ifdef _WIN32
    return "Winsock error " + std::to_string(WSAGetLastError());
#else
    return std::strerror(errno);
#endif
}

static std::string address_string(const Address &address) {
    char host[NI_MAXHOST]{}, service[NI_MAXSERV]{};
    if (getnameinfo(address.data(), address.length, host, sizeof(host), service, sizeof(service), NI_NUMERICHOST | NI_NUMERICSERV) != 0) return "?";
    return address.family() == AF_INET6 ? "[" + std::string(host) + "]:" + service : std::string(host) + ":" + service;
}

static Address resolve(const std::string &host, int port, int family, bool passive = false) {
    addrinfo hints{};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = passive ? AI_PASSIVE : 0;
    addrinfo *results = nullptr;
    const auto port_text = std::to_string(port);
    int result = getaddrinfo(host.empty() ? nullptr : host.c_str(), port_text.c_str(), &hints, &results);
    if (result != 0 || !results) throw std::runtime_error("无法解析 " + host + ": " + gai_strerror(result));
    Address address;
    std::memcpy(&address.storage, results->ai_addr, results->ai_addrlen);
    address.length = static_cast<addrlen_t>(results->ai_addrlen);
    freeaddrinfo(results);
    return address;
}

static int parse_port(const std::string &value) {
    size_t used = 0;
    int port = std::stoi(value, &used);
    if (used != value.size() || port < 1 || port > 65535) throw std::runtime_error("无效端口: " + value);
    return port;
}

static std::string trim(std::string s);

static int parse_positive(const std::string &value, const std::string &name) {
    size_t used = 0;
    int number = std::stoi(value, &used);
    if (used != value.size() || number < 1) throw std::runtime_error(name + " 必须是正整数");
    return number;
}

static int parse_log_level(const std::string &value) {
    size_t used = 0;
    int number = std::stoi(value, &used);
    if (used != value.size() || number < 0 || number > 6) throw std::runtime_error("log_level 必须在 0 到 6 之间");
    return number;
}

static std::pair<int, int> parse_ports(const std::string &value) {
    auto comma = value.find(',');
    if (comma == std::string::npos || value.find(',', comma + 1) != std::string::npos) throw std::runtime_error("--ports 格式应为 10999,10998");
    int first = parse_port(trim(value.substr(0, comma)));
    int second = parse_port(trim(value.substr(comma + 1)));
    if (first == second) throw std::runtime_error("两个端口不能相同");
    return {first, second};
}

static std::pair<std::string, int> split_endpoint(const std::string &text) {
    if (text.empty()) throw std::runtime_error("地址不能为空");
    size_t colon = text.rfind(':');
    if (colon == std::string::npos) throw std::runtime_error("地址必须包含端口: " + text);
    std::string host = text.substr(0, colon);
    if (!host.empty() && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    if (host.empty()) throw std::runtime_error("地址缺少 IP: " + text);
    return {host, parse_port(text.substr(colon + 1))};
}

static std::string trim(std::string s) {
    auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

struct Config {
    std::string host = "6.kore.host";
    std::string listen_host = std::string(APP_ROLE) == "client" ? "127.0.0.1" : "::";
    std::string target_host = "127.0.0.1";
    std::string protocol = "both";
    std::string udp_transport = "direct";
    int udp_tunnel_port = std::string(APP_ROLE) == "client" ? 11000 : 0;
    int port1 = 10999, port2 = 10998, refresh_seconds = 60, idle_seconds = 120;
    int log_level = 4, sock_buf_kib = 1024;
    std::string legacy_listen, legacy_remote;
    bool udp = false, tcp = false;
};

static void set_config(Config &c, const std::string &key, const std::string &value) {
    if (key == "host" && std::string(APP_ROLE) != "client") throw std::runtime_error("host 仅适用于客户端");
    if (key == "target_host" && std::string(APP_ROLE) != "server") throw std::runtime_error("target_host 仅适用于服务端");
    if (key == "host") c.host = value;
    else if (key == "listen_host") c.listen_host = value;
    else if (key == "target_host") c.target_host = value;
    else if (key == "port1") c.port1 = parse_port(value);
    else if (key == "port2") c.port2 = parse_port(value);
    else if (key == "ports") { auto ports = parse_ports(value); c.port1 = ports.first; c.port2 = ports.second; }
    else if (key == "protocol") c.protocol = value;
    else if (key == "udp_transport") c.udp_transport = value;
    else if (key == "udp_tunnel_port") {
        if (value == "0" && std::string(APP_ROLE) == "server") c.udp_tunnel_port = 0;
        else c.udp_tunnel_port = parse_port(value);
    }
    else if (key == "refresh_seconds") c.refresh_seconds = parse_positive(value, key);
    else if (key == "udp_idle_seconds") c.idle_seconds = parse_positive(value, key);
    else if (key == "log_level") c.log_level = parse_log_level(value);
    else if (key == "sock_buf") { c.sock_buf_kib = parse_positive(value, key); if (c.sock_buf_kib < 10 || c.sock_buf_kib > 10240) throw std::runtime_error("sock_buf 必须在 10 到 10240 KiB 之间"); }
    else throw std::runtime_error("未知配置项: " + key);
}

static std::string executable_directory(const char *argv0) {
#ifdef _WIN32
    (void)argv0;
    char path[MAX_PATH]{};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string executable(path);
#elif defined(__linux__)
    char path[4096]{};
    auto length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    std::string executable = length > 0 ? std::string(path, static_cast<size_t>(length)) : argv0;
#elif defined(__APPLE__)
    char path[4096]{};
    uint32_t length = sizeof(path);
    std::string executable = _NSGetExecutablePath(path, &length) == 0 ? path : argv0;
#else
    std::string executable(argv0);
#endif
    auto slash = executable.find_last_of("/\\");
    return slash == std::string::npos ? "." : executable.substr(0, slash);
}

static Config parse_args(int argc, char **argv) {
    Config c;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            std::cout << "用法: dst-" << APP_ROLE << " [选项]" << (std::string(APP_ROLE) == "client" ? " [目标域名]" : "") << "\n"
                      << "  --protocol udp|tcp|both      双端口转发协议，默认 both\n"
                      << "  --ports 10999,10998          两个游戏端口\n"
                      << "  --udp-transport direct|tcp   客户端 UDP 跨公网传输方式\n"
                      << "  --udp-tunnel-port N          IPv6 TCP 隧道端口，服务端 0 表示关闭\n"
                      << "  --listen-host IP             本地监听地址\n"
                      << (std::string(APP_ROLE) == "client" ? "  --host 域名或IPv6            客户端目标，默认 6.kore.host\n" : "  --target-host IP或域名       服务端目标，默认 127.0.0.1\n")
                      << "  --config 文件                指定配置文件\n"
                      << "  --refresh-seconds N          目标域名重新解析间隔\n"
                      << "  --udp-idle-seconds N         UDP 会话空闲时间\n"
                      << "  --log-level 0..6             日志等级，默认 4\n"
                      << "  --sock-buf KiB               socket 缓冲区，10..10240\n"
                      << "  --version                    显示版本\n"
                      << "兼容单路: -l IP:端口 -r IP:端口 -u|-t\n";
            std::exit(0);
        }
        if (arg == "--version" || arg == "-V") { std::cout << "DST IPv6 Bridge 2.1.0\n"; std::exit(0); }
    }
    std::string config_path = executable_directory(argv[0]) + "/dst-" + APP_ROLE + ".conf";
    bool explicit_config = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--") break;
        if (std::string(argv[i]) == "--config") {
            if (++i == argc) throw std::runtime_error("--config 缺少路径");
            config_path = argv[i]; explicit_config = true;
        } else if (std::string(argv[i]).rfind("--config=", 0) == 0) {
            config_path = std::string(argv[i]).substr(9); explicit_config = true;
        }
    }
    if (config_path.empty()) throw std::runtime_error("--config 路径不能为空");
    std::ifstream file(config_path);
    if (file) {
        std::string line;
        int number = 0;
        while (std::getline(file, line)) {
            ++number;
            line = trim(line);
            if (line.empty() || line[0] == '#') continue;
            auto equal = line.find('=');
            if (equal == std::string::npos) throw std::runtime_error(config_path + ":" + std::to_string(number) + " 缺少 =");
            try { set_config(c, trim(line.substr(0, equal)), trim(line.substr(equal + 1))); }
            catch (const std::exception &e) { throw std::runtime_error(config_path + ":" + std::to_string(number) + " " + e.what()); }
        }
    } else if (explicit_config) throw std::runtime_error("无法读取配置文件: " + config_path);
    std::string positional;
    bool positional_only = false;
    bool host_option = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--" && !positional_only) { positional_only = true; continue; }
        if (positional_only) {
            if (!positional.empty() || std::string(APP_ROLE) != "client") throw std::runtime_error("多余的位置参数: " + arg);
            positional = arg; continue;
        }
        if (arg == "-u") { c.udp = true; continue; }
        if (arg == "-t") { c.tcp = true; continue; }
        if (arg == "--disable-color" || arg == "--enable-color" || arg == "--log-position") continue;
        if (arg == "--config") {
            if (++i == argc) throw std::runtime_error(arg + " 缺少值");
            continue;
        }
        if (arg == "--log-level" || arg == "--sock-buf") {
            if (++i == argc) throw std::runtime_error(arg + " 缺少值");
            std::string key = arg.substr(2); std::replace(key.begin(), key.end(), '-', '_');
            set_config(c, key, argv[i]); continue;
        }
        if (arg == "-l" || arg == "-r") {
            if (++i == argc) throw std::runtime_error(arg + " 缺少地址");
            (arg == "-l" ? c.legacy_listen : c.legacy_remote) = argv[i];
            continue;
        }
        if (arg.rfind("--", 0) == 0) {
            auto equal = arg.find('=');
            std::string key = arg.substr(2, equal == std::string::npos ? std::string::npos : equal - 2);
            if (key == "config") continue;
            std::string value;
            if (equal != std::string::npos) value = arg.substr(equal + 1);
            else { if (++i == argc) throw std::runtime_error(arg + " 缺少值"); value = argv[i]; }
            if (key == "port1" || key == "port2" || key == "ports" || key == "protocol" || key == "udp-transport" || key == "udp-tunnel-port" || key == "host" || key == "listen-host" || key == "target-host" || key == "refresh-seconds" || key == "udp-idle-seconds" || key == "log-level" || key == "sock-buf") {
                if (key == "host") host_option = true;
                std::replace(key.begin(), key.end(), '-', '_'); set_config(c, key, value);
            } else throw std::runtime_error("未知参数: " + arg);
            continue;
        }
        if (!arg.empty() && arg[0] == '-') throw std::runtime_error("未知参数: " + arg);
        if (!positional.empty() || std::string(APP_ROLE) != "client") throw std::runtime_error("多余的位置参数: " + arg);
        positional = arg;
    }
    if (!positional.empty() && host_option) throw std::runtime_error("目标地址只能通过位置参数或 --host 指定一次");
    if (!positional.empty()) c.host = positional;
    if (c.port1 == c.port2 || c.refresh_seconds < 1 || c.idle_seconds < 1) throw std::runtime_error("端口必须不同，时间参数必须大于 0");
    if (c.protocol != "udp" && c.protocol != "tcp" && c.protocol != "both") throw std::runtime_error("--protocol 只能是 udp、tcp 或 both");
    if (c.udp_transport != "direct" && c.udp_transport != "tcp") throw std::runtime_error("--udp-transport 只能是 direct 或 tcp");
    if (std::string(APP_ROLE) == "server" && c.udp_transport != "direct") throw std::runtime_error("--udp-transport 仅适用于客户端");
    if (std::string(APP_ROLE) == "client" && c.udp_transport == "tcp" && c.protocol == "tcp") throw std::runtime_error("--udp-transport tcp 需要启用 UDP 游戏协议");
    if (std::string(APP_ROLE) == "server" && c.udp_tunnel_port != 0 && c.protocol == "tcp") throw std::runtime_error("启用 UDP 隧道需要启用 UDP 游戏协议");
    if (c.udp_tunnel_port == c.port1 || c.udp_tunnel_port == c.port2) throw std::runtime_error("隧道端口不能与游戏端口相同");
    if (!c.legacy_listen.empty() || !c.legacy_remote.empty()) {
        if (c.legacy_listen.empty() || c.legacy_remote.empty() || (!c.udp && !c.tcp)) throw std::runtime_error("原版模式需要 -l、-r 和 -u 或 -t");
    } else if (c.udp || c.tcp) throw std::runtime_error("-u/-t 仅用于 -l/-r 原版模式");
    return c;
}

struct Session {
    socket_t socket = invalid_socket;
    Address source;
    clock_type::time_point last;
};

static std::string peer_key(const Address &address) {
    return std::string(reinterpret_cast<const char *>(&address.storage), address.length);
}

static void udp_mapping(const std::string &listen_host, const std::string &target_host, int listen_port, int target_port, int listen_family, int target_family, int refresh_seconds, int idle_seconds) {
    Address local = resolve(listen_host, listen_port, listen_family, true);
    socket_t listener = socket(local.family(), SOCK_DGRAM, IPPROTO_UDP);
    if (listener == invalid_socket) throw std::runtime_error("创建 UDP socket 失败: " + error_text());
    apply_socket_buffer(listener);
    if (local.family() == AF_INET6) { int yes = 1; setsockopt(listener, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char *>(&yes), sizeof(yes)); }
    if (bind(listener, local.data(), local.length) != 0) { auto error = error_text(); close_socket(listener); throw std::runtime_error("监听 " + address_string(local) + " 失败: " + error); }
    say("UDP 已监听 " + address_string(local) + " -> " + target_host + ":" + std::to_string(target_port));
    std::map<std::string, Session> sessions;
    Address remote;
    clock_type::time_point resolved_at{};
    while (running) {
        fd_set read_set;
        FD_ZERO(&read_set); FD_SET(listener, &read_set);
        socket_t max_fd = listener;
        for (auto &entry : sessions) { FD_SET(entry.second.socket, &read_set); max_fd = std::max(max_fd, entry.second.socket); }
        timeval timeout{1, 0};
        int ready = select(static_cast<int>(max_fd + 1), &read_set, nullptr, nullptr, &timeout);
        if (ready < 0) { if (running) throw std::runtime_error("UDP select 失败: " + error_text()); break; }
        auto now = clock_type::now();
        if (FD_ISSET(listener, &read_set)) {
            char packet[65535];
            Address source; source.length = sizeof(source.storage);
            int size = recvfrom(listener, packet, sizeof(packet), 0, source.data(), &source.length);
            if (size >= 0) {
                std::string key = peer_key(source);
                auto it = sessions.find(key);
                if (it == sessions.end() && sessions.size() < FD_SETSIZE - 1) {
                    try {
                        if (resolved_at == clock_type::time_point{} || now - resolved_at >= std::chrono::seconds(refresh_seconds)) {
                            try { remote = resolve(target_host, target_port, target_family); say("目标地址: " + address_string(remote)); }
                            catch (const std::exception &e) {
                                if (resolved_at == clock_type::time_point{}) throw;
                                say(std::string("重新解析失败，继续使用上次地址: ") + e.what());
                            }
                            resolved_at = now;
                        }
                        socket_t peer = socket(remote.family(), SOCK_DGRAM, IPPROTO_UDP);
                        if (peer != invalid_socket) apply_socket_buffer(peer);
                        if (peer == invalid_socket || connect(peer, remote.data(), remote.length) != 0) {
                            if (peer != invalid_socket) close_socket(peer);
                            throw std::runtime_error("连接目标失败: " + error_text());
                        }
#ifndef _WIN32
                        if (peer >= FD_SETSIZE) { close_socket(peer); throw std::runtime_error("UDP 会话达到 select 描述符上限"); }
#endif
                        it = sessions.emplace(key, Session{peer, source, now}).first;
                    } catch (const std::exception &e) { say(e.what()); }
                }
                if (it != sessions.end()) {
                    it->second.last = now;
                    if (send(it->second.socket, packet, size, 0) < 0) say("UDP 发送失败: " + error_text());
                }
            }
        }
        for (auto it = sessions.begin(); it != sessions.end();) {
            auto &session = it->second;
            if (FD_ISSET(session.socket, &read_set)) {
                char packet[65535];
                int size = recv(session.socket, packet, sizeof(packet), 0);
                if (size >= 0) {
                    sendto(listener, packet, size, 0, session.source.data(), session.source.length);
                    session.last = now;
                }
            }
            if (now - session.last >= std::chrono::seconds(idle_seconds)) { close_socket(session.socket); it = sessions.erase(it); }
            else ++it;
        }
    }
    for (auto &entry : sessions) close_socket(entry.second.socket);
    close_socket(listener);
}

static void tcp_mapping(const std::string &listen_host, const std::string &target_host, int listen_port, int target_port, int listen_family, int target_family, int refresh_seconds) {
    Address local = resolve(listen_host, listen_port, listen_family, true);
    Address remote = resolve(target_host, target_port, target_family);
    auto resolved_at = clock_type::now();
    socket_t listener = socket(local.family(), SOCK_STREAM, IPPROTO_TCP);
    if (listener == invalid_socket) throw std::runtime_error("创建 TCP socket 失败: " + error_text());
    apply_socket_buffer(listener);
    int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof(yes));
    if (local.family() == AF_INET6) setsockopt(listener, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char *>(&yes), sizeof(yes));
    if (bind(listener, local.data(), local.length) != 0 || listen(listener, 128) != 0) { auto error = error_text(); close_socket(listener); throw std::runtime_error("TCP 监听失败: " + error); }
    say("TCP 已监听 " + address_string(local) + " -> " + address_string(remote));
    while (running) {
        fd_set set; FD_ZERO(&set); FD_SET(listener, &set); timeval timeout{1, 0};
        int ready = select(static_cast<int>(listener + 1), &set, nullptr, nullptr, &timeout);
        if (ready < 0) { if (running) throw std::runtime_error("TCP select 失败: " + error_text()); break; }
        if (ready == 0) continue;
        socket_t client = accept(listener, nullptr, nullptr);
        if (client == invalid_socket) continue;
        if (active_tcp_connections.fetch_add(1) >= 1024) { active_tcp_connections.fetch_sub(1); close_socket(client); continue; }
        apply_socket_buffer(client);
        if (clock_type::now() - resolved_at >= std::chrono::seconds(refresh_seconds)) {
            try { remote = resolve(target_host, target_port, target_family); say("TCP 目标地址: " + address_string(remote)); }
            catch (const std::exception &e) { say(std::string("TCP 重新解析失败，继续使用上次地址: ") + e.what()); }
            resolved_at = clock_type::now();
        }
        Address destination = remote;
        std::thread([client, destination] {
            struct ConnectionGuard { ~ConnectionGuard() { active_tcp_connections.fetch_sub(1); } } guard;
            socket_t upstream = socket(destination.family(), SOCK_STREAM, IPPROTO_TCP);
            if (upstream != invalid_socket) apply_socket_buffer(upstream);
            if (upstream == invalid_socket || connect(upstream, destination.data(), destination.length) != 0) {
                if (upstream != invalid_socket) close_socket(upstream);
                close_socket(client); return;
            }
            while (running) {
                fd_set set; FD_ZERO(&set); FD_SET(client, &set); FD_SET(upstream, &set);
                timeval timeout{1, 0};
                if (select(static_cast<int>(std::max(client, upstream) + 1), &set, nullptr, nullptr, &timeout) < 0) break;
                auto copy = [](socket_t from, socket_t to) {
                    char buffer[16384]; int size = recv(from, buffer, sizeof(buffer), 0);
                    if (size <= 0) return false;
                    int offset = 0;
                    while (offset < size) { int sent = send(to, buffer + offset, size - offset, 0); if (sent <= 0) return false; offset += sent; }
                    return true;
                };
                if ((FD_ISSET(client, &set) && !copy(client, upstream)) || (FD_ISSET(upstream, &set) && !copy(upstream, client))) break;
            }
            close_socket(upstream); close_socket(client);
        }).detach();
    }
    close_socket(listener);
}

// Tunnel protocol v1: 8-byte handshake ("DPM1", game port, zero flags), then
// repeated 2-byte network-order lengths followed by complete UDP datagrams.
constexpr size_t tunnel_max_datagram = 65507;
constexpr size_t tunnel_max_queue_bytes = 256 * 1024;
static std::atomic<int> active_tunnel_connections{0};

static bool selectable(socket_t sock) {
#ifdef _WIN32
    return sock != invalid_socket;
#else
    return sock >= 0 && sock < FD_SETSIZE;
#endif
}

static bool set_nonblocking(socket_t sock) {
#ifdef _WIN32
    u_long mode = 1;
    return ioctlsocket(sock, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(sock, F_GETFL, 0);
    return flags >= 0 && fcntl(sock, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

static bool would_block() {
#ifdef _WIN32
    int code = WSAGetLastError();
    return code == WSAEWOULDBLOCK || code == WSAEINPROGRESS || code == WSAEINTR;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS || errno == EINTR;
#endif
}

static bool wait_socket(socket_t sock, bool write, int milliseconds) {
    fd_set set; FD_ZERO(&set); FD_SET(sock, &set);
    timeval timeout{milliseconds / 1000, (milliseconds % 1000) * 1000};
    int result = write ? select(static_cast<int>(sock + 1), nullptr, &set, nullptr, &timeout)
                       : select(static_cast<int>(sock + 1), &set, nullptr, nullptr, &timeout);
    return result > 0;
}

static socket_t connect_tunnel(const std::string &host, int port) {
    Address remote = resolve(host, port, AF_INET6);
    socket_t sock = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (!selectable(sock)) { if (sock != invalid_socket) close_socket(sock); throw std::runtime_error("创建隧道 TCP socket 失败"); }
    apply_socket_buffer(sock);
    if (!set_nonblocking(sock)) { close_socket(sock); throw std::runtime_error("隧道 TCP 非阻塞设置失败"); }
    int yes = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&yes), sizeof(yes));
    setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char *>(&yes), sizeof(yes));
    int result = connect(sock, remote.data(), remote.length);
    if (result != 0 && !would_block()) { auto error = error_text(); close_socket(sock); throw std::runtime_error("隧道连接失败: " + error); }
    if (result != 0) {
        if (!wait_socket(sock, true, 3000)) { close_socket(sock); throw std::runtime_error("隧道连接超时"); }
        int error = 0;
        addrlen_t length = sizeof(error);
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &length) != 0 || error != 0) {
            close_socket(sock); throw std::runtime_error("隧道连接失败，socket error " + std::to_string(error));
        }
    }
    return sock;
}

static bool read_exact(socket_t sock, unsigned char *data, size_t length) {
    size_t read_count = 0;
    while (running && read_count < length) {
        if (!wait_socket(sock, false, 3000)) return false;
        int n = recv(sock, reinterpret_cast<char *>(data + read_count), static_cast<int>(length - read_count), 0);
        if (n < 0 && would_block()) continue;
        if (n <= 0) return false;
        read_count += static_cast<size_t>(n);
    }
    return read_count == length;
}

static bool write_exact(socket_t sock, const unsigned char *data, size_t length) {
    size_t written = 0;
    while (running && written < length) {
        if (!wait_socket(sock, true, 3000)) return false;
        int n = send(sock, reinterpret_cast<const char *>(data + written), static_cast<int>(length - written), 0);
        if (n < 0 && would_block()) continue;
        if (n <= 0) return false;
        written += static_cast<size_t>(n);
    }
    return written == length;
}

static bool read_frame(socket_t sock, std::vector<unsigned char> &payload) {
    unsigned char header[2];
    if (!read_exact(sock, header, sizeof(header))) return false;
    size_t length = (static_cast<size_t>(header[0]) << 8) | header[1];
    if (length == 0 || length > tunnel_max_datagram) return false;
    payload.resize(length);
    return read_exact(sock, payload.data(), payload.size());
}

static bool write_frame(socket_t sock, const unsigned char *data, size_t length) {
    if (length == 0 || length > tunnel_max_datagram) return false;
    unsigned char header[2]{static_cast<unsigned char>(length >> 8), static_cast<unsigned char>(length)};
    return write_exact(sock, header, sizeof(header)) && write_exact(sock, data, length);
}

static void tunnel_server_connection(socket_t client, const std::string &target_host, int port1, int port2, int idle_seconds) {
    struct Guard { ~Guard() { active_tunnel_connections.fetch_sub(1); } } guard;
    if (!selectable(client) || !set_nonblocking(client)) { close_socket(client); return; }
    int yes = 1;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&yes), sizeof(yes));
    setsockopt(client, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char *>(&yes), sizeof(yes));
    unsigned char hello[8];
    if (!read_exact(client, hello, sizeof(hello)) || std::memcmp(hello, "DPM1", 4) != 0 || hello[6] != 0 || hello[7] != 0) { close_socket(client); return; }
    int game_port = (static_cast<int>(hello[4]) << 8) | hello[5];
    if (game_port != port1 && game_port != port2) { close_socket(client); return; }
    socket_t backend = invalid_socket;
    try {
        Address target = resolve(target_host, game_port, AF_INET);
        backend = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (!selectable(backend) || connect(backend, target.data(), target.length) != 0) throw std::runtime_error("隧道 UDP 目标连接失败");
        apply_socket_buffer(backend);
        auto last = clock_type::now();
        while (running && clock_type::now() - last < std::chrono::seconds(idle_seconds)) {
            fd_set readable; FD_ZERO(&readable); FD_SET(client, &readable); FD_SET(backend, &readable);
            timeval timeout{0, 100000};
            int ready = select(static_cast<int>(std::max(client, backend) + 1), &readable, nullptr, nullptr, &timeout);
            if (ready < 0) break;
            if (FD_ISSET(client, &readable)) {
                std::vector<unsigned char> payload;
                if (!read_frame(client, payload)) break;
                if (send(backend, reinterpret_cast<const char *>(payload.data()), static_cast<int>(payload.size()), 0) < 0) break;
                last = clock_type::now();
            }
            if (FD_ISSET(backend, &readable)) {
                unsigned char payload[tunnel_max_datagram + 1];
                int n = recv(backend, reinterpret_cast<char *>(payload), sizeof(payload), 0);
                if (n <= 0 || static_cast<size_t>(n) > tunnel_max_datagram || !write_frame(client, payload, static_cast<size_t>(n))) break;
                last = clock_type::now();
            }
        }
    } catch (const std::exception &e) { say(e.what()); }
    if (backend != invalid_socket) close_socket(backend);
    close_socket(client);
}

static void tunnel_server_listener(const std::string &listen_host, const std::string &target_host, int tunnel_port, int port1, int port2, int idle_seconds) {
    Address local = resolve(listen_host, tunnel_port, AF_INET6, true);
    socket_t listener = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (!selectable(listener)) { if (listener != invalid_socket) close_socket(listener); throw std::runtime_error("创建隧道监听 socket 失败"); }
    int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof(yes));
    setsockopt(listener, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char *>(&yes), sizeof(yes));
    if (bind(listener, local.data(), local.length) != 0 || listen(listener, 128) != 0) {
        auto error = error_text(); close_socket(listener); throw std::runtime_error("TCP 隧道监听失败: " + error);
    }
    say("UDP over TCP 隧道已监听 " + address_string(local));
    while (running) {
        if (!wait_socket(listener, false, 1000)) continue;
        socket_t client = accept(listener, nullptr, nullptr);
        if (client == invalid_socket) continue;
        if (active_tunnel_connections.fetch_add(1) >= 1024) { active_tunnel_connections.fetch_sub(1); close_socket(client); continue; }
        std::thread([=] { tunnel_server_connection(client, target_host, port1, port2, idle_seconds); }).detach();
    }
    close_socket(listener);
}

struct ClientTunnelSession {
    Address source;
    socket_t listener;
    std::string host;
    int tunnel_port, game_port, idle_seconds;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::vector<unsigned char>> pending;
    size_t queued_bytes = 0;
    clock_type::time_point last = clock_type::now();
    std::atomic<bool> alive{true};

    void enqueue(const unsigned char *data, size_t size) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            while (!pending.empty() && (pending.size() >= 128 || queued_bytes + size > tunnel_max_queue_bytes)) {
                queued_bytes -= pending.front().size(); pending.pop_front();
            }
            pending.emplace_back(data, data + size);
            queued_bytes += size;
            last = clock_type::now();
        }
        ready.notify_one();
    }
    bool expired() {
        std::lock_guard<std::mutex> lock(mutex);
        return clock_type::now() - last >= std::chrono::seconds(idle_seconds);
    }
    void touch() { std::lock_guard<std::mutex> lock(mutex); last = clock_type::now(); }
};

static void tunnel_client_worker(std::shared_ptr<ClientTunnelSession> session) {
    while (running && !session->expired()) {
        socket_t tcp = invalid_socket;
        try {
            tcp = connect_tunnel(session->host, session->tunnel_port);
            unsigned char hello[8]{'D','P','M','1', static_cast<unsigned char>(session->game_port >> 8), static_cast<unsigned char>(session->game_port), 0, 0};
            if (!write_exact(tcp, hello, sizeof(hello))) throw std::runtime_error("隧道握手发送失败");
            std::atomic<bool> connected{true};
            std::thread writer([&] {
                while (running && connected && !session->expired()) {
                    std::vector<unsigned char> outgoing;
                    {
                        std::unique_lock<std::mutex> lock(session->mutex);
                        session->ready.wait_for(lock, std::chrono::milliseconds(200), [&] { return !session->pending.empty() || !connected || !running; });
                        if (!connected || !running) break;
                        if (!session->pending.empty()) {
                            outgoing = std::move(session->pending.front());
                            session->queued_bytes -= outgoing.size();
                            session->pending.pop_front();
                        }
                    }
                    if (!outgoing.empty() && !write_frame(tcp, outgoing.data(), outgoing.size())) { connected = false; break; }
                }
            });
            while (running && connected && !session->expired()) {
                if (wait_socket(tcp, false, 100)) {
                    std::vector<unsigned char> incoming;
                    if (!read_frame(tcp, incoming)) break;
                    sendto(session->listener, reinterpret_cast<const char *>(incoming.data()), static_cast<int>(incoming.size()), 0, session->source.data(), session->source.length);
                    session->touch();
                }
            }
            connected = false;
            session->ready.notify_all();
            writer.join();
        } catch (const std::exception &e) { say(std::string("UDP 隧道重连: ") + e.what()); }
        if (tcp != invalid_socket) close_socket(tcp);
        if (running && !session->expired()) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    session->alive = false;
}

static void udp_tunnel_client_mapping(const std::string &listen_host, const std::string &target_host, int game_port, int tunnel_port, int idle_seconds) {
    Address local = resolve(listen_host, game_port, AF_INET, true);
    socket_t listener = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (!selectable(listener)) { if (listener != invalid_socket) close_socket(listener); throw std::runtime_error("创建本地 UDP socket 失败"); }
    apply_socket_buffer(listener);
    if (bind(listener, local.data(), local.length) != 0) { auto error = error_text(); close_socket(listener); throw std::runtime_error("本地 UDP 监听失败: " + error); }
    say("UDP 已监听 " + address_string(local) + " -> IPv6 TCP 隧道 " + target_host + ":" + std::to_string(tunnel_port));
    std::map<std::string, std::shared_ptr<ClientTunnelSession>> sessions;
    while (running) {
        if (wait_socket(listener, false, 200)) {
            unsigned char packet[tunnel_max_datagram + 1];
            Address source; source.length = sizeof(source.storage);
            int n = recvfrom(listener, reinterpret_cast<char *>(packet), sizeof(packet), 0, source.data(), &source.length);
            if (n > 0 && static_cast<size_t>(n) <= tunnel_max_datagram) {
                std::string key = peer_key(source);
                auto it = sessions.find(key);
                if (it != sessions.end() && !it->second->alive) it = sessions.erase(it);
                if (it == sessions.end() && sessions.size() < 1024) {
                    auto session = std::make_shared<ClientTunnelSession>();
                    session->source = source; session->listener = listener; session->host = target_host;
                    session->tunnel_port = tunnel_port; session->game_port = game_port; session->idle_seconds = idle_seconds;
                    it = sessions.emplace(key, session).first;
                    std::thread([session] { tunnel_client_worker(session); }).detach();
                }
                if (it != sessions.end()) it->second->enqueue(packet, static_cast<size_t>(n));
            }
        }
        for (auto it = sessions.begin(); it != sessions.end();) {
            if (!it->second->alive) it = sessions.erase(it); else ++it;
        }
    }
    close_socket(listener);
}

// Query Google's IPv6 DNS resolver directly for the source IPv6 address it sees.
static std::string public_ipv6() {
    const unsigned char query[] = {0x42,0x17, 0x01,0x00, 0,1, 0,0, 0,0, 0,0,
        4,'o','-','o',6,'m','y','a','d','d','r',1,'l',6,'g','o','o','g','l','e',3,'c','o','m',0, 0,16, 0,1};
    auto parse_response = [](const unsigned char *response, int n) -> std::string {
        if (n <= 12 || response[0] != 0x42 || response[1] != 0x17) return "";
        for (int i = 12; i + 13 < n; ++i) {
            if (response[i] != 0xc0 || response[i+2] != 0 || response[i+3] != 16 || response[i+4] != 0 || response[i+5] != 1) continue;
            int length = (response[i+10] << 8) | response[i+11];
            if (length < 2 || i + 12 + length > n) continue;
            int text_length = response[i+12];
            if (text_length < 2 || text_length > length - 1) continue;
            std::string text(reinterpret_cast<const char *>(response+i+13), text_length);
            in6_addr parsed{};
            if (inet_pton(AF_INET6, text.c_str(), &parsed) == 1) return text;
        }
        return "";
    };
    try {
        Address dns = resolve("2001:4860:4860::8888", 53, AF_INET6);
        socket_t sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        if (selectable(sock)) {
            sendto(sock, reinterpret_cast<const char *>(query), sizeof(query), 0, dns.data(), dns.length);
            if (wait_socket(sock, false, 1500)) {
                unsigned char response[1500];
                int n = recv(sock, reinterpret_cast<char *>(response), sizeof(response), 0);
                std::string found = parse_response(response, n);
                close_socket(sock);
                if (!found.empty()) return found;
            } else {
                close_socket(sock);
            }
        } else if (sock != invalid_socket) close_socket(sock);
    } catch (...) {}
    try {
        socket_t sock = connect_tunnel("2001:4860:4860::8888", 53);
        unsigned char header[2]{static_cast<unsigned char>(sizeof(query) >> 8), static_cast<unsigned char>(sizeof(query))};
        if (!write_exact(sock, header, sizeof(header)) || !write_exact(sock, query, sizeof(query)) || !read_exact(sock, header, sizeof(header))) { close_socket(sock); return ""; }
        int length = (header[0] << 8) | header[1];
        if (length < 12 || length > 4096) { close_socket(sock); return ""; }
        std::vector<unsigned char> response(static_cast<size_t>(length));
        bool ok = read_exact(sock, response.data(), response.size());
        close_socket(sock);
        return ok ? parse_response(response.data(), length) : "";
    } catch (...) { return ""; }
}

int main(int argc, char **argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 1;
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
    std::signal(SIGINT, stop_signal);
    std::signal(SIGTERM, stop_signal);
    try {
        Config config = parse_args(argc, argv);
        selected_log_level = config.log_level;
        socket_buffer_size = config.sock_buf_kib * 1024;
        const bool legacy = !config.legacy_listen.empty();
        if (!legacy) {
            say(std::string("DST IPv6 Bridge ") + (std::string(APP_ROLE) == "client" ? "客户端" : "服务端"));
            if (std::string(APP_ROLE) == "server") {
                std::thread([] {
                    std::string ip = public_ipv6();
                    if (running) say(ip.empty() ? "未能通过 DNS 获取公网 IPv6；映射仍会运行" : "检测到公网 IPv6: " + ip);
                }).detach();
            } else {
                auto address = resolve(config.host, config.port1, AF_INET6);
                say("域名解析: " + address_string(address));
                say("游戏控制台输入: c_connect(\"127.0.0.1\")");
            }
        }
        std::vector<std::thread> workers;
        std::mutex error_mutex;
        std::string first_error;
        auto launch = [&](auto fn) {
            workers.emplace_back([&, fn] { try { fn(); } catch (const std::exception &e) {
                std::lock_guard<std::mutex> lock(error_mutex); if (first_error.empty()) first_error = e.what(); running = false;
            }});
        };
        if (legacy) {
            auto local = split_endpoint(config.legacy_listen), remote = split_endpoint(config.legacy_remote);
            int lf = local.first.find(':') != std::string::npos ? AF_INET6 : AF_INET;
            int rf = remote.first.find(':') != std::string::npos ? AF_INET6 : AF_INET;
            if (config.udp) launch([=] { udp_mapping(local.first, remote.first, local.second, remote.second, lf, rf, config.refresh_seconds, config.idle_seconds); });
            if (config.tcp) launch([=] { tcp_mapping(local.first, remote.first, local.second, remote.second, lf, rf, config.refresh_seconds); });
        } else {
            bool client = std::string(APP_ROLE) == "client";
            if (!client && config.udp_tunnel_port != 0) {
                launch([=] { tunnel_server_listener(config.listen_host, config.target_host, config.udp_tunnel_port, config.port1, config.port2, config.idle_seconds); });
            }
            for (int port : {config.port1, config.port2}) {
                std::string target = client ? config.host : config.target_host;
                int lf = client ? AF_INET : AF_INET6, rf = client ? AF_INET6 : AF_INET;
                if (config.protocol == "udp" || config.protocol == "both") {
                    if (client && config.udp_transport == "tcp") launch([=] { udp_tunnel_client_mapping(config.listen_host, target, port, config.udp_tunnel_port, config.idle_seconds); });
                    else launch([=] { udp_mapping(config.listen_host, target, port, port, lf, rf, config.refresh_seconds, config.idle_seconds); });
                }
                if (config.protocol == "tcp" || config.protocol == "both") launch([=] { tcp_mapping(config.listen_host, target, port, port, lf, rf, config.refresh_seconds); });
            }
        }
        for (auto &worker : workers) worker.join();
        if (!first_error.empty()) throw std::runtime_error(first_error);
        say("映射已停止");
    } catch (const std::exception &e) {
        std::cerr << "启动失败: " << e.what() << std::endl;
#ifdef _WIN32
        if (argc == 1) { std::cout << "按回车键关闭窗口..." << std::endl; std::cin.get(); }
#endif
        return 1;
    }
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
