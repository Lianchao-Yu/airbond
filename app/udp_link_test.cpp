// udp_link_test — minimal dual-link UDP echo test for stage P2.3.
//
// One UDP socket per physical link, each pinned with SO_BINDTODEVICE, so
// traffic really leaves and arrives on that interface. No protocol header yet.
//
// Usage:
//   udp_link_test listen --port P --links eth0=LOCAL_IP,wlan0=LOCAL_IP [--count N]
//   udp_link_test send   --port P --links eth0=LOCAL_IP,... --peers eth0=PEER_IP,...
//                        [--count N] [--timeout-ms T]

#include "socket.hpp"
#include "Epoll.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <utility>
#include <vector>

namespace {

using multipath::SocketFd;
using Clock = std::chrono::steady_clock;

struct Link {
    std::string iface;
    std::string local_ip;
    std::string peer_ip;
    SocketFd sock;
};

// Parse "eth0=10.77.0.1,wlan0=10.83.222.164" into links.
bool parse_links(const std::string &spec, std::vector<Link> &links) {
    std::size_t pos = 0;
    while (pos < spec.size()) {
        const std::size_t comma = spec.find(',', pos);
        const std::string item =
            spec.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        pos = (comma == std::string::npos) ? spec.size() : comma + 1;
        if (item.empty()) continue;

        const std::size_t eq = item.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= item.size()) return false;

        Link link;
        link.iface = item.substr(0, eq);
        link.local_ip = item.substr(eq + 1);
        links.push_back(std::move(link));
    }
    return !links.empty();
}

// Fill each link's peer_ip from "eth0=10.77.0.2,wlan0=10.83.222.238".
bool assign_peers(const std::string &spec, std::vector<Link> &links) {
    std::size_t pos = 0;
    while (pos < spec.size()) {
        const std::size_t comma = spec.find(',', pos);
        const std::string item =
            spec.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        pos = (comma == std::string::npos) ? spec.size() : comma + 1;
        if (item.empty()) continue;

        const std::size_t eq = item.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= item.size()) return false;
        const std::string iface = item.substr(0, eq);
        const std::string ip = item.substr(eq + 1);

        bool matched = false;
        for (Link &link : links) {
            if (link.iface == iface) {
                link.peer_ip = ip;
                matched = true;
            }
        }
        if (!matched) return false;
    }
    for (const Link &link : links) {
        if (link.peer_ip.empty()) return false;
    }
    return true;
}

// Create + pin to device + bind local address for every link. Port 0 = kernel picks.
bool open_links(std::vector<Link> &links, uint16_t port) {
    for (Link &link : links) {
        if (!SocketFd::create_udp(link.sock, true) ||
            !link.sock.bind_to_device(link.iface.c_str()) ||
            !link.sock.bind_ipv4(link.local_ip.c_str(), port)) {
            std::fprintf(stderr, "link %s: bind_to_device/bind %s failed: %s\n",
                         link.iface.c_str(), link.local_ip.c_str(), std::strerror(errno));
            return false;
        }
    }
    return true;
}

// Listen on all links and echo datagrams back to their sender.
// Level-triggered epoll; sockets are non-blocking so each ready socket is
// drained until EAGAIN.
int run_listen(std::vector<Link> &links, uint16_t port, int count) {
    if (!open_links(links, port)) return 1;

    multipath::EpollFd epoll;
    if (!epoll.create()) {
        std::perror("epoll_create1");
        return 1;
    }

    for (std::size_t i = 0; i < links.size(); ++i) {
        std::printf("[listen] link=%s local=%s:%u\n", links[i].iface.c_str(),
                    links[i].local_ip.c_str(), port);
        // data.u32 stores the index into `links`.
        if (!epoll.add(links[i].sock.get(), EPOLLIN, static_cast<uint32_t>(i))) {
            std::perror("epoll_ctl(ADD)");
            return 1;
        }
    }
    std::printf("[listen] waiting for datagrams (Ctrl-C to stop)\n");

    constexpr int kMaxEvents = 16;
    epoll_event events[kMaxEvents];
    int echoed = 0;

    while (count <= 0 || echoed < count) {
        const int ready = epoll.wait(events, kMaxEvents, -1);
        if (ready < 0) {
            std::perror("epoll_wait");
            return 1;
        }

        for (int i = 0; i < ready; ++i) {
            const uint32_t tag = events[i].data.u32;
            if (tag >= links.size()) {
                std::fprintf(stderr, "epoll_wait: bad tag %u\n", tag);
                continue;
            }
            if (!(events[i].events & EPOLLIN)) {
                std::fprintf(stderr, "link=%s: unexpected epoll event 0x%x\n",
                             links[tag].iface.c_str(), events[i].events);
                continue;
            }
            Link &link = links[tag];

            // Non-blocking socket: drain every queued datagram on this link.
            for (;;) {
                uint8_t buf[2048];
                sockaddr_in from{};
                const ssize_t len = link.sock.recv_from(buf, sizeof(buf), &from);
                if (len < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;  // queue empty
                    std::perror("recv_from");
                    break;
                }

                char from_ip[INET_ADDRSTRLEN] = {};
                if (!::inet_ntop(AF_INET, &from.sin_addr, from_ip, sizeof(from_ip))) {
                    std::perror("inet_ntop");
                    continue;
                }
                const uint16_t from_port = ntohs(from.sin_port);
                std::printf("[recv] link=%s from=%s:%u len=%zd\n", link.iface.c_str(),
                            from_ip, from_port, len);

                // Echo back to the sender through the same pinned socket.
                if (link.sock.send_to(from_ip, from_port, buf,
                                      static_cast<std::size_t>(len)) != len) {
                    if (errno != EAGAIN && errno != EWOULDBLOCK) {
                        std::perror("send_to(echo)");
                    }
                } else {
                    ++echoed;
                }
                if (count > 0 && echoed >= count) break;
            }
            if (count > 0 && echoed >= count) break;
        }
    }
    return 0;
}

int run_send(std::vector<Link> &links, uint16_t port, int count, int timeout_ms) {
    if (!open_links(links, 0)) return 1;

    int failed = 0;
    for (Link &link : links) {
        std::printf("[send] link=%s local=%s -> peer=%s:%u\n", link.iface.c_str(),
                    link.local_ip.c_str(), link.peer_ip.c_str(), port);
        int echoed = 0;
        double rtt_sum_ms = 0.0;

        for (int seq = 0; seq < count; ++seq) {
            const std::string payload = "PING " + link.iface + " " + std::to_string(seq);
            const auto start = Clock::now();
            if (link.sock.send_to(link.peer_ip.c_str(), port,
                                  reinterpret_cast<const uint8_t *>(payload.data()),
                                  payload.size()) != static_cast<ssize_t>(payload.size())) {
                std::perror("send_to");
                continue;
            }

            // Wait for the echo with a timeout so a lost datagram does not hang.
            pollfd p{link.sock.get(), POLLIN, 0};
            if (::poll(&p, 1, timeout_ms) <= 0) continue;

            uint8_t buf[2048];
            sockaddr_in from{};
            const ssize_t n = link.sock.recv_from(buf, sizeof(buf), &from);
            if (n < 0) continue;

            if (static_cast<std::size_t>(n) == payload.size() &&
                std::memcmp(buf, payload.data(), payload.size()) == 0) {
                ++echoed;
                rtt_sum_ms +=
                    std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            }
        }

        const int lost = count - echoed;
        std::printf("[done] link=%s %d/%d echoed, loss %d%%, avg %.2f ms\n",
                    link.iface.c_str(), echoed, count, count > 0 ? 100 * lost / count : 0,
                    echoed > 0 ? rtt_sum_ms / echoed : 0.0);
        if (lost > 0) ++failed;
    }
    return failed == 0 ? 0 : 1;
}

void print_usage(const char *argv0) {
    std::fprintf(stderr,
                 "Usage:\n"
                 "  %s listen --port P --links eth0=LOCAL_IP,wlan0=LOCAL_IP [--count N]\n"
                 "  %s send   --port P --links eth0=LOCAL_IP,... --peers eth0=PEER_IP,... "
                 "[--count N] [--timeout-ms T]\n",
                 argv0, argv0);
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 2;
    }
    const std::string mode = argv[1];
    if (mode != "listen" && mode != "send") {
        print_usage(argv[0]);
        return 2;
    }

    uint16_t port = 0;
    int count = -1;
    int timeout_ms = 500;
    std::string link_spec;
    std::string peer_spec;

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool has_value = (i + 1 < argc);
        if (arg == "--port" && has_value) {
            port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--count" && has_value) {
            count = std::atoi(argv[++i]);
        } else if (arg == "--timeout-ms" && has_value) {
            timeout_ms = std::atoi(argv[++i]);
        } else if (arg == "--links" && has_value) {
            link_spec = argv[++i];
        } else if (arg == "--peers" && has_value) {
            peer_spec = argv[++i];
        } else {
            print_usage(argv[0]);
            return 2;
        }
    }

    if (port == 0 || link_spec.empty()) {
        print_usage(argv[0]);
        return 2;
    }

    std::vector<Link> links;
    if (!parse_links(link_spec, links)) {
        std::fprintf(stderr, "bad --links format\n");
        return 2;
    }

    if (mode == "listen") {
        if (count < 0) count = 0;  // 0 = echo until Ctrl-C
        return run_listen(links, port, count);
    }

    if (count < 0) count = 5;
    if (peer_spec.empty() || !assign_peers(peer_spec, links)) {
        std::fprintf(stderr, "bad or incomplete --peers\n");
        return 2;
    }
    return run_send(links, port, count, timeout_ms);
}
