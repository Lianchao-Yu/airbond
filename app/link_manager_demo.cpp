// link_manager_demo — minimal two-end LinkManager demo over UDP loopback.
//
// Prober side sends PROBE every --interval-ms; responder side answers
// PROBE_ACK. State transitions and probe statistics are printed so the demo
// can be wrapped with scripts/netem_test.sh for P2.6 quality verification.

#include "linkmanager/link_manager.hpp"
#include "transport/udp_transport.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

namespace {

using multipath::LinkManager;
using multipath::LinkState;
using multipath::LinkStatus;
using multipath::ProbeConfig;
using multipath::UdpTransport;
using multipath::UdpTransportConfig;

struct Args {
    int seconds = 5;
    uint16_t port = 9600;
    unsigned interval_ms = 100;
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
                 "Usage: %s [--seconds N] [--port P] [--interval-ms M]\n"
                 "  default: seconds=5 port=9600 interval-ms=100\n",
                 argv0);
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
        } else {
            return false;
        }
    }
    return args.seconds > 0 && args.port != 0 && args.interval_ms > 0;
}

}  // namespace

int main(int argc, char** argv) {
    Args args;
    if (!parse_args(argc, argv, args)) {
        print_usage(argv[0]);
        return 2;
    }

    ProbeConfig prober_cfg;
    prober_cfg.probe_interval_ns = static_cast<uint64_t>(args.interval_ms) * 1'000'000ULL;
    prober_cfg.probe_timeout_ns = prober_cfg.probe_interval_ns * 3;

    // The responder only serves PROBE -> PROBE_ACK; its own probe timer is
    // effectively disabled (1 hour) so it does not generate extra traffic.
    ProbeConfig responder_cfg;
    responder_cfg.probe_interval_ns = 3600ULL * 1'000'000'000ULL;
    responder_cfg.probe_timeout_ns = responder_cfg.probe_interval_ns;

    LinkManager prober(0xAAAAu, prober_cfg);
    LinkManager responder(0xBBBBu, responder_cfg);

    UdpTransportConfig server_udp;
    server_udp.local_ip = "127.0.0.1";
    server_udp.local_port = args.port;
    server_udp.nonblocking = true;
    if (!responder.add_link(0, std::make_unique<UdpTransport>(server_udp))) {
        std::fprintf(stderr, "responder: failed to bind 127.0.0.1:%u\n", args.port);
        return 1;
    }

    UdpTransportConfig client_udp;
    client_udp.local_ip = "127.0.0.1";
    client_udp.local_port = 0;  // kernel picks a free source port
    client_udp.peer_ip = "127.0.0.1";
    client_udp.peer_port = args.port;
    client_udp.nonblocking = true;
    if (!prober.add_link(0, std::make_unique<UdpTransport>(client_udp))) {
        std::fprintf(stderr, "prober: failed to create UDP transport\n");
        return 1;
    }

    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto deadline = start + std::chrono::seconds(args.seconds);
    auto next_print = start;
    LinkState last_state = LinkState::Down;

    while (Clock::now() < deadline) {
        if (!prober.poll_once(20) || !responder.poll_once(0)) {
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
            std::printf("t=%.2f state=%-8s sent=%llu acks=%llu lost=%llu "
                        "loss=%.2f rtt=%.2f jitter=%.2f\n",
                        t, state_name(st.state),
                        static_cast<unsigned long long>(st.probes_sent),
                        static_cast<unsigned long long>(st.acks_received),
                        static_cast<unsigned long long>(st.probes_lost),
                        st.packet_loss_rate, st.rtt_ms, st.jitter_ms);
            std::fflush(stdout);
            next_print = now + std::chrono::milliseconds(500);
        }
    }
    return 0;
}
