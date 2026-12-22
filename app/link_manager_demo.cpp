// link_manager_demo — minimal two-end LinkManager demo.
//
// Roles:
//   loopback  (default): prober + responder in one process on 127.0.0.1
//   prober              : send PROBE to --peer:--port (or all --links peers)
//   responder           : bind --bind:--port (0.0.0.0 = all) and answer PROBE_ACK
//
// Multi-link:
//   --links "eth0=10.77.0.1,wlan0=10.83.222.164"
//   responder: each entry is <iface>=<local_ip> ("-" as iface skips SO_BINDTODEVICE)
//   prober   : each entry is <label>=<peer_ip> (label is display only; routing picks the NIC)

#include "linkmanager/link_manager.hpp"
#include "transport/udp_transport.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

using multipath::LinkManager;
using multipath::LinkState;
using multipath::LinkStatus;
using multipath::ProbeConfig;
using multipath::UdpTransport;
using multipath::UdpTransportConfig;

enum class Role { Loopback, Prober, Responder };

struct LinkSpec {
    std::string label;
    std::string ip;
};

struct Args {
    int seconds = 5;
    uint16_t port = 9600;
    unsigned interval_ms = 100;
    Role role = Role::Loopback;
    std::string bind_ip = "0.0.0.0";
    std::string peer_ip;
    std::string iface;
    std::string links;
    std::vector<LinkSpec> link_specs;
};

const char* state_name(LinkState state) {
    switch (state) {
    case LinkState::Active:
        return "Active";
    case LinkState::Degraded:
        return "Degraded";
    case LinkState::Down:
        return "Down";
    }
    return "Unknown";
}

void print_usage(const char* argv0) {
    std::fprintf(stderr,
                 "Usage: %s [--role loopback|prober|responder] [--seconds N] "
                 "[--port P] [--interval-ms M]\n"
                 "          [--bind IP] [--peer IP] [--iface IFACE]\n"
                 "          [--links \"label=ip,label=ip\"]\n"
                 "  loopback : prober + responder on 127.0.0.1 (default)\n"
                 "  prober   : send PROBE to --peer:--port or every --links peer\n"
                 "  responder: bind --bind:--port (or every --links local ip) and answer PROBE_ACK\n",
                 argv0);
}

bool parse_link_specs(const std::string& spec, std::vector<LinkSpec>& out) {
    std::size_t pos = 0;
    while (pos < spec.size()) {
        const std::size_t comma = spec.find(',', pos);
        const std::string item =
            spec.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        pos = (comma == std::string::npos) ? spec.size() : comma + 1;
        if (item.empty()) continue;

        const std::size_t eq = item.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= item.size()) return false;
        out.push_back(LinkSpec{item.substr(0, eq), item.substr(eq + 1)});
    }
    return !out.empty() && out.size() <= multipath::MAX_LINKS;
}

bool parse_args(int argc, char** argv, Args& args) {
    for (int i = 1; i < argc; ++i) {
        const std::string opt = argv[i];
        const bool has_value = (i + 1 < argc);
        if (opt == "--seconds" && has_value) {
            args.seconds = std::atoi(argv[++i]);
        } else if (opt == "--port" && has_value) {
            args.port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (opt == "--interval-ms" && has_value) {
            args.interval_ms = static_cast<unsigned>(std::atoi(argv[++i]));
        } else if (opt == "--role" && has_value) {
            const std::string role = argv[++i];
            if (role == "loopback") {
                args.role = Role::Loopback;
            } else if (role == "prober") {
                args.role = Role::Prober;
            } else if (role == "responder") {
                args.role = Role::Responder;
            } else {
                return false;
            }
        } else if (opt == "--bind" && has_value) {
            args.bind_ip = argv[++i];
        } else if (opt == "--peer" && has_value) {
            args.peer_ip = argv[++i];
        } else if (opt == "--iface" && has_value) {
            args.iface = argv[++i];
        } else if (opt == "--links" && has_value) {
            args.links = argv[++i];
        } else {
            return false;
        }
    }
    if (args.seconds <= 0 || args.port == 0 || args.interval_ms == 0) return false;
    if (!args.links.empty()) {
        if (args.role == Role::Loopback) return false;
        if (!parse_link_specs(args.links, args.link_specs)) return false;
    } else if (args.role == Role::Prober && args.peer_ip.empty()) {
        return false;
    }
    return true;
}

ProbeConfig make_prober_cfg(const Args& args) {
    ProbeConfig cfg;
    cfg.probe_interval_ns = static_cast<uint64_t>(args.interval_ms) * 1'000'000ULL;
    cfg.probe_timeout_ns = cfg.probe_interval_ns * 3;
    // Keep the RTT thresholds below probe_timeout_ms even for small intervals.
    const double timeout_ms = static_cast<double>(cfg.probe_timeout_ns) / 1'000'000.0;
    if (!(cfg.degrade_on_rtt_ms < timeout_ms)) {
        cfg.degrade_on_rtt_ms = timeout_ms * 0.5;
        cfg.recover_on_rtt_ms = timeout_ms * 0.25;
    }
    return cfg;
}

// Responder only serves PROBE -> PROBE_ACK; its own probe timer is effectively
// disabled (1 hour) so it does not generate extra probe traffic.
ProbeConfig make_responder_cfg() {
    ProbeConfig cfg;
    cfg.probe_interval_ns = 3600ULL * 1'000'000'000ULL;
    cfg.probe_timeout_ns = cfg.probe_interval_ns;
    return cfg;
}

void print_status_line(double t, const std::string& tag, const LinkStatus& st) {
    std::printf("t=%.2f %s state=%-8s sent=%llu acks=%llu lost=%llu "
                "loss=%.2f rtt=%.2f jitter=%.2f\n",
                t, tag.c_str(), state_name(st.state),
                static_cast<unsigned long long>(st.probes_sent),
                static_cast<unsigned long long>(st.acks_received),
                static_cast<unsigned long long>(st.probes_lost),
                st.packet_loss_rate, st.rtt_ms, st.jitter_ms);
}

int run_multi_link(Args& args) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto deadline = start + std::chrono::seconds(args.seconds);

    if (args.role == Role::Responder) {
        LinkManager responder(0xBBBBu, make_responder_cfg());
        for (std::size_t i = 0; i < args.link_specs.size(); ++i) {
            const LinkSpec& ls = args.link_specs[i];
            UdpTransportConfig udp;
            if (ls.label != "-") udp.iface = ls.label;
            udp.local_ip = ls.ip;
            udp.local_port = args.port;
            udp.nonblocking = true;
            if (!responder.add_link(static_cast<uint8_t>(i),
                                    std::make_unique<UdpTransport>(udp))) {
                std::fprintf(stderr, "responder: failed to bind link %zu (%s) %s:%u\n", i,
                             ls.label.c_str(), ls.ip.c_str(), args.port);
                return 1;
            }
            std::printf("[responder] link=%zu iface=%s bind=%s:%u\n", i, ls.label.c_str(),
                        ls.ip.c_str(), args.port);
        }
        std::fflush(stdout);
        while (Clock::now() < deadline) {
            if (!responder.poll_once(50)) {
                std::fprintf(stderr, "poll_once failed\n");
                return 1;
            }
        }
        return 0;
    }

    // Prober with one link slot per --links entry.
    LinkManager prober(0xAAAAu, make_prober_cfg(args));
    for (std::size_t i = 0; i < args.link_specs.size(); ++i) {
        const LinkSpec& ls = args.link_specs[i];
        UdpTransportConfig udp;
        udp.local_ip = "0.0.0.0";
        udp.local_port = 0;
        udp.peer_ip = ls.ip;
        udp.peer_port = args.port;
        udp.nonblocking = true;
        if (!prober.add_link(static_cast<uint8_t>(i), std::make_unique<UdpTransport>(udp))) {
            std::fprintf(stderr, "prober: failed to create link %zu (%s)\n", i,
                         ls.label.c_str());
            return 1;
        }
        std::printf("[prober] link=%zu label=%s -> peer=%s:%u\n", i, ls.label.c_str(),
                    ls.ip.c_str(), args.port);
    }
    std::fflush(stdout);

    std::vector<LinkState> last_states(args.link_specs.size(), LinkState::Down);
    auto next_print = start;
    while (Clock::now() < deadline) {
        if (!prober.poll_once(20)) {
            std::fprintf(stderr, "poll_once failed\n");
            return 1;
        }
        const auto now = Clock::now();
        const double t = std::chrono::duration<double>(now - start).count();
        const bool periodic = (now >= next_print);
        for (std::size_t i = 0; i < args.link_specs.size(); ++i) {
            LinkStatus st{};
            if (!prober.get_link_status(static_cast<uint8_t>(i), st)) {
                std::fprintf(stderr, "get_link_status(%zu) failed\n", i);
                return 1;
            }
            const bool changed = (st.state != last_states[i]);
            const std::string tag =
                "link=" + std::to_string(i) + "(" + args.link_specs[i].label + ")";
            if (changed) {
                std::printf("t=%.2f %s STATE %s -> %s\n", t, tag.c_str(),
                            state_name(last_states[i]), state_name(st.state));
                last_states[i] = st.state;
            }
            if (changed || periodic) print_status_line(t, tag, st);
        }
        if (periodic) {
            std::fflush(stdout);
            next_print = now + std::chrono::milliseconds(500);
        }
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Args args;
    if (!parse_args(argc, argv, args)) {
        print_usage(argv[0]);
        return 2;
    }
    if (!args.link_specs.empty()) return run_multi_link(args);

    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto deadline = start + std::chrono::seconds(args.seconds);

    if (args.role == Role::Responder) {
        LinkManager responder(0xBBBBu, make_responder_cfg());
        UdpTransportConfig udp;
        udp.iface = args.iface;
        udp.local_ip = args.bind_ip;
        udp.local_port = args.port;
        udp.nonblocking = true;
        if (!responder.add_link(0, std::make_unique<UdpTransport>(udp))) {
            std::fprintf(stderr, "responder: failed to bind %s:%u\n",
                         args.bind_ip.c_str(), args.port);
            return 1;
        }
        std::printf("[responder] listening on %s:%u for %ds\n", args.bind_ip.c_str(),
                    args.port, args.seconds);
        std::fflush(stdout);
        while (Clock::now() < deadline) {
            if (!responder.poll_once(50)) {
                std::fprintf(stderr, "poll_once failed\n");
                return 1;
            }
        }
        return 0;
    }

    // Single-link prober (+ in-process responder for loopback mode).
    LinkManager prober(0xAAAAu, make_prober_cfg(args));
    std::unique_ptr<LinkManager> responder;

    if (args.role == Role::Loopback) {
        responder = std::make_unique<LinkManager>(0xBBBBu, make_responder_cfg());
        UdpTransportConfig server_udp;
        server_udp.local_ip = "127.0.0.1";
        server_udp.local_port = args.port;
        server_udp.nonblocking = true;
        if (!responder->add_link(0, std::make_unique<UdpTransport>(server_udp))) {
            std::fprintf(stderr, "responder: failed to bind 127.0.0.1:%u\n", args.port);
            return 1;
        }
    }

    UdpTransportConfig client_udp;
    client_udp.iface = args.iface;
    client_udp.local_ip = (args.role == Role::Loopback) ? "127.0.0.1" : args.bind_ip;
    client_udp.local_port = 0;  // kernel picks a free source port
    client_udp.peer_ip = (args.role == Role::Loopback) ? "127.0.0.1" : args.peer_ip;
    client_udp.peer_port = args.port;
    client_udp.nonblocking = true;
    if (!prober.add_link(0, std::make_unique<UdpTransport>(client_udp))) {
        std::fprintf(stderr, "prober: failed to create UDP transport\n");
        return 1;
    }
    if (args.role == Role::Prober) {
        std::printf("[prober] local=%s -> peer=%s:%u for %ds\n", args.bind_ip.c_str(),
                    args.peer_ip.c_str(), args.port, args.seconds);
        std::fflush(stdout);
    }

    auto next_print = start;
    LinkState last_state = LinkState::Down;

    while (Clock::now() < deadline) {
        if (!prober.poll_once(20) || (responder && !responder->poll_once(0))) {
            std::fprintf(stderr, "poll_once failed\n");
            return 1;
        }

        const auto now = Clock::now();
        LinkStatus st{};
        if (!prober.get_link_status(0, st)) {
            std::fprintf(stderr, "get_link_status failed\n");
            return 1;
        }

        const bool changed = (st.state != last_state);
        if (changed || now >= next_print) {
            const double t = std::chrono::duration<double>(now - start).count();
            if (changed) {
                std::printf("t=%.2f STATE %s -> %s\n", t, state_name(last_state),
                            state_name(st.state));
                last_state = st.state;
            }
            print_status_line(t, "", st);
            std::fflush(stdout);
            next_print = now + std::chrono::milliseconds(500);
        }
    }
    return 0;
}
