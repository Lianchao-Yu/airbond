// Unit tests for the protocol codec (include/protocal.hpp).
//
// Ordered as:
//   1. Golden Bytes  — encoded bytes match the protocol layout exactly
//   2. Round-trip    — encode -> decode preserves every field and payload byte
//   3. Negative      — invalid input / invalid packets are rejected
//   4. Boundary      — length, sequence, link-id and packet-count limits
//   5. Robustness    — arbitrary/truncated buffers are safe (run with ASan+UBSan)
//
// Framework-free: a failing CHECK prints its line, run() prints one line per
// test, and main() returns non-zero if anything failed (so ctest sees it).

#include "linkmanager/dedup_window.hpp"
#include "linkmanager/link_manager.hpp"
#include "protocal/protocal.hpp"
#include "traffic/TrafficRouter.hpp"
#include "traffic/tx_fec.hpp"
#include "transport/transport.hpp"
#include "transport/udp_transport.hpp"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <netinet/in.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using multipath::DedupWindow;
using multipath::FEC;
using multipath::CommonHeader;
using multipath::FecHeader;
using multipath::LinkManager;
using multipath::LinkPools;
using multipath::LinkState;
using multipath::LinkStatus;
using multipath::SelectedLinks;
using multipath::PacketType;
using multipath::PacketView;
using multipath::PacketSend;
using multipath::ProbeConfig;
using multipath::TrafficRouter;

int g_checks = 0;
int g_failed = 0;

// Evaluate one condition and remember its source text for the failure report.
void check(bool ok, const char* expr, int line) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("    FAIL line %d: %s\n", line, expr);
    }
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// Run one test function and print PASS/FAIL for it.
void run(const char* name, void (*fn)()) {
    const int failed_before = g_failed;
    fn();
    std::printf("%s  %s\n", g_failed == failed_before ? "[ OK ]" : "[FAIL]", name);
}

void section(const char* title) {
    std::printf("\n== %s ==\n", title);
}

void fill(uint8_t* buf, std::size_t n, uint8_t value) {
    for (std::size_t i = 0; i < n; ++i) buf[i] = value;
}

bool all_equal(const uint8_t* buf, std::size_t n, uint8_t value) {
    for (std::size_t i = 0; i < n; ++i)
        if (buf[i] != value) return false;
    return true;
}

// A valid header with recognisable values; tests override individual fields.
CommonHeader sample_header() {
    CommonHeader h;
    h.version = multipath::PROTOCOL_VERSION;
    h.type = PacketType::CTRL;
    h.type_seq = 0x01020304u;
    h.link_id = 2;
    h.session_id = 0xA1B2C3D4u;
    h.payload_length = 0x0102;
    return h;
}

// Build a PacketSend for packet_encode(). payload_length is derived from the
// data size (+ 7 B FEC header for FEC), so tests only supply the actual data.
PacketSend make_send(PacketType type, const uint8_t* data, std::size_t data_size,
                     uint8_t fec_count = 2) {
    PacketSend p;
    p.common_header = sample_header();
    p.common_header.type = type;
    p.data = data;
    p.data_size = data_size;

    const bool is_fec = type == PacketType::FEC;
    p.common_header.payload_length =
        static_cast<uint16_t>(data_size + (is_fec ? multipath::FEC_HEADER_SIZE : 0));
    if (is_fec) {
        FecHeader f;
        f.base_seq = 0x11223344u;
        f.packet_count = fec_count;
        f.length_xor = 0xABCD;
        p.fec_header = f;
    }
    return p;
}

// ================================================================ 1. Golden Bytes

void test_golden_integer_codec() {
    // 16-bit, big-endian: 0x1234 -> 12 34
    uint8_t b16[2] = {};
    CHECK(multipath::write_uint16(b16, 0x1234));
    CHECK(b16[0] == 0x12 && b16[1] == 0x34);
    uint16_t v16 = 0;
    CHECK(multipath::read_uint16(b16, v16));
    CHECK(v16 == 0x1234);

    // 32-bit, big-endian: 0x01020304 -> 01 02 03 04
    uint8_t b32[4] = {};
    CHECK(multipath::write_uint32(b32, 0x01020304u));
    CHECK(b32[0] == 0x01 && b32[1] == 0x02 && b32[2] == 0x03 && b32[3] == 0x04);
    uint32_t v32 = 0;
    CHECK(multipath::read_uint32(b32, v32));
    CHECK(v32 == 0x01020304u);
}

void test_golden_common_header() {
    // Layout: version(1) type(1) type_seq(4) link_id(1) session(4) payload_len(2)
    const std::array<uint8_t, 13> expected = {
        0x01, 0x01, 0x01, 0x02, 0x03, 0x04, 0x02,
        0xA1, 0xB2, 0xC3, 0xD4, 0x01, 0x02};

    std::array<uint8_t, 20> buf;
    fill(buf.data(), buf.size(), 0xEE);

    const CommonHeader in = sample_header();
    CHECK(multipath::encode_common_header(in, buf.data(), buf.size()));
    CHECK(std::memcmp(buf.data(), expected.data(), expected.size()) == 0);
    // Sentinel tail untouched: nothing written past 13 bytes.
    CHECK(all_equal(buf.data() + multipath::COMMON_HEADER_SIZE,
                    buf.size() - multipath::COMMON_HEADER_SIZE, 0xEE));
}

void test_golden_fec_header() {
    // Layout: base_seq(4) packet_count(1) length_xor(2)
    const std::array<uint8_t, 7> expected = {0x11, 0x22, 0x33, 0x44, 0x02, 0xAB, 0xCD};

    std::array<uint8_t, 11> buf;
    fill(buf.data(), buf.size(), 0xEE);

    FecHeader in;
    in.base_seq = 0x11223344u;
    in.packet_count = 2;
    in.length_xor = 0xABCD;

    CHECK(multipath::encode_fec_header(in, buf.data(), buf.size()));
    CHECK(std::memcmp(buf.data(), expected.data(), expected.size()) == 0);
    CHECK(all_equal(buf.data() + multipath::FEC_HEADER_SIZE,
                    buf.size() - multipath::FEC_HEADER_SIZE, 0xEE));
}

void test_golden_ctrl_packet() {
    // [13 B common header][4 B control data]
    const uint8_t data[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    const PacketSend p = make_send(PacketType::CTRL, data, sizeof(data));

    const uint8_t expected[] = {
        0x01, 0x01, 0x01, 0x02, 0x03, 0x04, 0x02,
        0xA1, 0xB2, 0xC3, 0xD4, 0x00, 0x04,
        0xDE, 0xAD, 0xBE, 0xEF};

    uint8_t buf[32];
    fill(buf, sizeof(buf), 0xEE);
    CHECK(multipath::packet_encode(p, buf, sizeof(buf)));
    CHECK(std::memcmp(buf, expected, sizeof(expected)) == 0);
    CHECK(all_equal(buf + sizeof(expected), sizeof(buf) - sizeof(expected), 0xEE));
}

void test_golden_fec_packet() {
    // [13 B common header][7 B FEC header][3 B XOR data]
    // payload_length = 7 + 3 = 10 = 0x000A
    const uint8_t data[3] = {0xAA, 0xBB, 0xCC};
    const PacketSend p = make_send(PacketType::FEC, data, sizeof(data));

    const uint8_t expected[] = {
        0x01, 0x03, 0x01, 0x02, 0x03, 0x04, 0x02,
        0xA1, 0xB2, 0xC3, 0xD4, 0x00, 0x0A,
        0x11, 0x22, 0x33, 0x44, 0x02, 0xAB, 0xCD,
        0xAA, 0xBB, 0xCC};

    uint8_t buf[32];
    fill(buf, sizeof(buf), 0xEE);
    CHECK(multipath::packet_encode(p, buf, sizeof(buf)));
    CHECK(std::memcmp(buf, expected, sizeof(expected)) == 0);
    CHECK(all_equal(buf + sizeof(expected), sizeof(buf) - sizeof(expected), 0xEE));
}

void test_golden_probe_packet() {
    // PROBE has no payload: exactly 13 bytes, payload_length = 0.
    const PacketSend p = make_send(PacketType::PROBE, nullptr, 0);

    const uint8_t expected[] = {
        0x01, 0x04, 0x01, 0x02, 0x03, 0x04, 0x02,
        0xA1, 0xB2, 0xC3, 0xD4, 0x00, 0x00};

    uint8_t buf[20];
    fill(buf, sizeof(buf), 0xEE);
    CHECK(multipath::packet_encode(p, buf, sizeof(buf)));
    CHECK(std::memcmp(buf, expected, sizeof(expected)) == 0);
    CHECK(all_equal(buf + sizeof(expected), sizeof(buf) - sizeof(expected), 0xEE));
}

// ================================================================ 2. Round-trip

void test_roundtrip_common_header_all_types() {
    const PacketType types[] = {PacketType::CTRL, PacketType::VIDEO, PacketType::FEC,
                                PacketType::PROBE, PacketType::PROBE_ACK};
    for (PacketType type : types) {
        CommonHeader in = sample_header();
        in.type = type;
        in.type_seq = 0xFFFFFFFFu;
        in.session_id = 0x80000000u;

        uint8_t buf[multipath::COMMON_HEADER_SIZE] = {};
        CHECK(multipath::encode_common_header(in, buf, sizeof(buf)));

        CommonHeader out;
        CHECK(multipath::decode_common_header(buf, sizeof(buf), out));
        CHECK(out.version == in.version && out.type == in.type &&
              out.type_seq == in.type_seq && out.link_id == in.link_id &&
              out.session_id == in.session_id && out.payload_length == in.payload_length);
    }
}

void test_roundtrip_fec_header() {
    FecHeader in;
    in.base_seq = 0x11223344u;
    in.packet_count = 2;
    in.length_xor = 0xABCD;

    uint8_t buf[multipath::FEC_HEADER_SIZE] = {};
    CHECK(multipath::encode_fec_header(in, buf, sizeof(buf)));

    FecHeader out;
    CHECK(multipath::decode_fec_header(buf, sizeof(buf), out));
    CHECK(out.base_seq == in.base_seq);
    CHECK(out.packet_count == in.packet_count);
    CHECK(out.length_xor == in.length_xor);
}

// Encode a full packet with make_send(), decode it back and compare every field
// and every payload byte.
void expect_roundtrip(PacketType type, const uint8_t* data, std::size_t data_size,
                      uint8_t fec_count = 2) {
    const PacketSend sent = make_send(type, data, data_size, fec_count);

    uint8_t buf[multipath::MAX_UDP_PAYLOAD] = {};
    CHECK(multipath::packet_encode(sent, buf, sizeof(buf)));

    const std::size_t total =
        multipath::COMMON_HEADER_SIZE + sent.common_header.payload_length;
    PacketView view;
    CHECK(multipath::packet_decode(buf, total, view));

    const CommonHeader& a = sent.common_header;
    const CommonHeader& b = view.common_header;
    CHECK(a.version == b.version);
    CHECK(a.type == b.type);
    CHECK(a.type_seq == b.type_seq);
    CHECK(a.link_id == b.link_id);
    CHECK(a.session_id == b.session_id);
    CHECK(a.payload_length == b.payload_length);
    CHECK(view.payload == buf + multipath::COMMON_HEADER_SIZE);

    if (type == PacketType::FEC) {
        CHECK(view.fec_header.has_value());
        CHECK(view.fec_header->base_seq == sent.fec_header->base_seq);
        CHECK(view.fec_header->packet_count == sent.fec_header->packet_count);
        CHECK(view.fec_header->length_xor == sent.fec_header->length_xor);
    } else {
        CHECK(!view.fec_header.has_value());
    }

    // For FEC packets the 7 B FEC header sits between common header and data.
    const std::size_t extra =
        (type == PacketType::FEC) ? multipath::FEC_HEADER_SIZE : 0;
    if (data_size > 0) {
        CHECK(std::memcmp(view.payload + extra, data, data_size) == 0);
    }
}

void test_roundtrip_all_packet_types() {
    const uint8_t data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const uint8_t probe_ack[4] = {0x01, 0x02, 0x03, 0x04};  // echoed session id
    expect_roundtrip(PacketType::CTRL, data, sizeof(data));
    expect_roundtrip(PacketType::VIDEO, data, sizeof(data));
    expect_roundtrip(PacketType::PROBE, nullptr, 0);
    expect_roundtrip(PacketType::PROBE_ACK, probe_ack, sizeof(probe_ack));
    expect_roundtrip(PacketType::FEC, data, sizeof(data), 1);
    expect_roundtrip(PacketType::FEC, data, sizeof(data), 4);
}

void test_packet_decode_view_reuse_clears_fec() {
    // Same view reused: FEC packet followed by CTRL packet must clear fec_header.
    const uint8_t xor_data[3] = {1, 2, 3};
    const PacketSend fec_send = make_send(PacketType::FEC, xor_data, sizeof(xor_data));
    const uint8_t ctrl_data[2] = {0xAA, 0xBB};
    const PacketSend ctrl_send = make_send(PacketType::CTRL, ctrl_data, sizeof(ctrl_data));

    uint8_t fec_buf[multipath::MAX_UDP_PAYLOAD] = {};
    uint8_t ctrl_buf[multipath::MAX_UDP_PAYLOAD] = {};
    CHECK(multipath::packet_encode(fec_send, fec_buf, sizeof(fec_buf)));
    CHECK(multipath::packet_encode(ctrl_send, ctrl_buf, sizeof(ctrl_buf)));

    PacketView view;
    CHECK(multipath::packet_decode(
        fec_buf, multipath::COMMON_HEADER_SIZE + fec_send.common_header.payload_length, view));
    CHECK(view.fec_header.has_value());

    CHECK(multipath::packet_decode(
        ctrl_buf, multipath::COMMON_HEADER_SIZE + ctrl_send.common_header.payload_length, view));
    CHECK(!view.fec_header.has_value());
    CHECK(!view.has_fec_header());
    CHECK(view.common_header.type == PacketType::CTRL);
    CHECK(view.payload == ctrl_buf + multipath::COMMON_HEADER_SIZE);
}

// ================================================================ 3. Negative

void test_negative_validate_packet_type() {
    CHECK(multipath::validate_packet_type(PacketType::CTRL));
    CHECK(multipath::validate_packet_type(PacketType::VIDEO));
    CHECK(multipath::validate_packet_type(PacketType::FEC));
    CHECK(multipath::validate_packet_type(PacketType::PROBE));
    CHECK(multipath::validate_packet_type(PacketType::PROBE_ACK));

    CHECK(!multipath::validate_packet_type(static_cast<PacketType>(0)));
    CHECK(!multipath::validate_packet_type(static_cast<PacketType>(6)));
    CHECK(!multipath::validate_packet_type(static_cast<PacketType>(255)));
}

void test_negative_validate_common_header_fields() {
    CommonHeader h = sample_header();
    h.payload_length = 10;  // valid for CTRL
    CHECK(multipath::validate_common_header(h));

    h.version = 0;
    CHECK(!multipath::validate_common_header(h));
    h.version = 2;
    CHECK(!multipath::validate_common_header(h));
    h.version = multipath::PROTOCOL_VERSION;

    h.link_id = 0;  // 0 is a valid link id
    CHECK(multipath::validate_common_header(h));
    h.link_id = 7;
    CHECK(multipath::validate_common_header(h));
    h.link_id = 8;
    CHECK(!multipath::validate_common_header(h));
    h.link_id = 255;
    CHECK(!multipath::validate_common_header(h));
    h.link_id = 1;

    h.type = static_cast<PacketType>(0);
    CHECK(!multipath::validate_common_header(h));
    h.type = static_cast<PacketType>(6);
    CHECK(!multipath::validate_common_header(h));
}

void test_negative_validate_fec_header() {
    FecHeader f;
    // Only 1..4 are allowed.
    for (uint8_t count = 0; count <= 6; ++count) {
        f.packet_count = count;
        const bool expected = count >= 1 && count <= multipath::MAX_FEC_GROUP_SIZE;
        CHECK(multipath::validate_fec_header(f) == expected);
    }
    f.packet_count = 255;
    CHECK(!multipath::validate_fec_header(f));
}

void test_negative_decode_header_rejections() {
    CommonHeader h;
    CHECK(!multipath::encode_common_header(sample_header(), nullptr, multipath::COMMON_HEADER_SIZE));
    CHECK(!multipath::decode_common_header(nullptr, multipath::COMMON_HEADER_SIZE, h));

    FecHeader f;
    CHECK(!multipath::encode_fec_header(FecHeader{}, nullptr, multipath::FEC_HEADER_SIZE));
    CHECK(!multipath::decode_fec_header(nullptr, multipath::FEC_HEADER_SIZE, f));

    // decode is pure serialisation: invalid version round-trips, then validate rejects it.
    CommonHeader in = sample_header();
    in.version = 9;
    uint8_t buf[multipath::COMMON_HEADER_SIZE] = {};
    CHECK(multipath::encode_common_header(in, buf, sizeof(buf)));
    CommonHeader out;
    CHECK(multipath::decode_common_header(buf, sizeof(buf), out));
    CHECK(out.version == 9);
    CHECK(!multipath::validate_common_header(out));
}

void test_negative_packet_decode_rejects_bad_input() {
    uint8_t good[multipath::MAX_UDP_PAYLOAD] = {};
    const uint8_t data[4] = {1, 2, 3, 4};
    const PacketSend send = make_send(PacketType::CTRL, data, sizeof(data));
    CHECK(multipath::packet_encode(send, good, sizeof(good)));
    const std::size_t total = multipath::COMMON_HEADER_SIZE + send.common_header.payload_length;

    // Sentinel view: every failing call must leave it untouched.
    PacketView view;
    view.common_header.type = PacketType::VIDEO;
    view.common_header.type_seq = 0xDEADBEEFu;
    view.fec_header = FecHeader{};
    view.fec_header->base_seq = 0xCAFEBABEu;
    const uint8_t* sentinel_payload = view.payload;
    auto unchanged = [&]() {
        return view.common_header.type == PacketType::VIDEO &&
               view.common_header.type_seq == 0xDEADBEEFu &&
               view.fec_header.has_value() &&
               view.fec_header->base_seq == 0xCAFEBABEu &&
               view.payload == sentinel_payload;
    };

    CHECK(!multipath::packet_decode(nullptr, total, view));
    CHECK(unchanged());
    CHECK(!multipath::packet_decode(good, 0, view));
    CHECK(unchanged());
    CHECK(!multipath::packet_decode(good, multipath::COMMON_HEADER_SIZE - 1, view));
    CHECK(unchanged());
    CHECK(!multipath::packet_decode(good, total - 2, view));  // truncated payload
    CHECK(unchanged());

    uint8_t oversized[multipath::MAX_UDP_PAYLOAD + 1] = {};
    CHECK(!multipath::packet_decode(oversized, sizeof(oversized), view));
    CHECK(unchanged());

    // Corrupt one field at a time on a valid encoded packet.
    uint8_t bad[multipath::MAX_UDP_PAYLOAD] = {};
    std::memcpy(bad, good, total);
    bad[0] = 2;  // version
    CHECK(!multipath::packet_decode(bad, total, view));
    CHECK(unchanged());

    std::memcpy(bad, good, total);
    bad[1] = 0;  // type
    CHECK(!multipath::packet_decode(bad, total, view));
    CHECK(unchanged());

    std::memcpy(bad, good, total);
    bad[6] = 8;  // link_id
    CHECK(!multipath::packet_decode(bad, total, view));
    CHECK(unchanged());

    // FEC packets with an illegal packet_count (must be 1..4).
    const PacketSend fec_send = make_send(PacketType::FEC, data, sizeof(data));
    uint8_t fec_buf[multipath::MAX_UDP_PAYLOAD] = {};
    const std::size_t fec_total =
        multipath::COMMON_HEADER_SIZE + fec_send.common_header.payload_length;
    for (uint8_t bad_count : {uint8_t{0}, uint8_t{5}}) {
        CHECK(multipath::packet_encode(fec_send, fec_buf, sizeof(fec_buf)));
        fec_buf[multipath::COMMON_HEADER_SIZE + 4] = bad_count;  // packet_count byte
        CHECK(!multipath::packet_decode(fec_buf, fec_total, view));
        CHECK(unchanged());
    }

    // FEC packet without XOR data (payload_length == 7) is rejected.
    const PacketSend tiny = make_send(PacketType::FEC, nullptr, 0);
    uint8_t tiny_buf[multipath::MAX_UDP_PAYLOAD] = {};
    CHECK(!multipath::packet_encode(tiny, tiny_buf, sizeof(tiny_buf)));

    // PROBE_ACK with payload_length 0 or != 4 is rejected by the header validator.
    for (uint16_t bad_len : {uint16_t{0}, uint16_t{3}, uint16_t{5}}) {
        CommonHeader h = sample_header();
        h.type = PacketType::PROBE_ACK;
        h.payload_length = bad_len;
        uint8_t ack_buf[multipath::COMMON_HEADER_SIZE + 8] = {};
        CHECK(multipath::encode_common_header(h, ack_buf, sizeof(ack_buf)));
        CHECK(!multipath::packet_decode(ack_buf,
                                        multipath::COMMON_HEADER_SIZE + bad_len, view));
        CHECK(unchanged());
    }
}

void test_negative_packet_encode_rejects_bad_input() {
    const uint8_t data[4] = {1, 2, 3, 4};
    const PacketSend good = make_send(PacketType::CTRL, data, sizeof(data));
    uint8_t buf[multipath::MAX_UDP_PAYLOAD] = {};

    // null buffer / capacity below the exact packet size (13 + 4 = 17)
    CHECK(!multipath::packet_encode(good, nullptr, sizeof(buf)));
    CHECK(!multipath::packet_encode(good, buf, 0));
    CHECK(!multipath::packet_encode(good, buf, 16));
    CHECK(multipath::packet_encode(good, buf, 17));

    // payload pointer missing while data_size > 0
    PacketSend p = good;
    p.data = nullptr;
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));

    // payload_length does not match data_size + headers
    p = good;
    p.common_header.payload_length = 5;
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));

    // invalid common header fields
    p = good;
    p.common_header.version = 2;
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));
    p = good;
    p.common_header.link_id = 8;
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));
    p = good;
    p.common_header.type = static_cast<PacketType>(0);
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));

    // FEC packet without fec_header / with illegal packet_count
    PacketSend f = make_send(PacketType::FEC, data, sizeof(data));
    f.fec_header.reset();
    CHECK(!multipath::packet_encode(f, buf, sizeof(buf)));
    f = make_send(PacketType::FEC, data, sizeof(data), 0);
    CHECK(!multipath::packet_encode(f, buf, sizeof(buf)));
    f = make_send(PacketType::FEC, data, sizeof(data), 5);
    CHECK(!multipath::packet_encode(f, buf, sizeof(buf)));

    // non-FEC packet carrying a fec_header
    p = good;
    p.fec_header = FecHeader{};
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));

    // PROBE must not carry data; CTRL must carry at least one byte
    p = make_send(PacketType::PROBE, data, sizeof(data));
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));
    p = make_send(PacketType::CTRL, nullptr, 0);
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));

    // PROBE_ACK must carry exactly 4 bytes (echoed session id): 0 and non-4 reject.
    const uint8_t probe_ack[4] = {0x01, 0x02, 0x03, 0x04};
    p = make_send(PacketType::PROBE_ACK, nullptr, 0);
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));
    p = make_send(PacketType::PROBE_ACK, probe_ack, 3);
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));
    p = make_send(PacketType::PROBE_ACK, probe_ack, 5);
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));
    p = make_send(PacketType::PROBE_ACK, probe_ack, sizeof(probe_ack));
    CHECK(multipath::packet_encode(p, buf, sizeof(buf)));

    // oversize: CTRL > 1187, VIDEO > 1180, FEC data > 1180
    static uint8_t big[multipath::MAX_UDP_PAYLOAD] = {};
    p = make_send(PacketType::CTRL, big, multipath::MAX_CTRL_PAYLOAD + 1);
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));
    p = make_send(PacketType::VIDEO, big, multipath::MAX_VIDEO_PAYLOAD + 1);
    CHECK(!multipath::packet_encode(p, buf, sizeof(buf)));
    f = make_send(PacketType::FEC, big, multipath::MAX_VIDEO_PAYLOAD + 1);
    CHECK(!multipath::packet_encode(f, buf, sizeof(buf)));
}

// ================================================================ 4. Boundary

void test_boundary_validate_payload_lengths() {
    struct PayloadCase {
        PacketType type;
        uint16_t length;
        bool valid;
    };
    // Upper bounds: CTRL/FEC 1200-13=1187, VIDEO 1200-13-7=1180.
    const PayloadCase cases[] = {
        {PacketType::CTRL, 0, false},     {PacketType::CTRL, 1, true},
        {PacketType::CTRL, 1187, true},   {PacketType::CTRL, 1188, false},

        {PacketType::VIDEO, 0, false},    {PacketType::VIDEO, 1, true},
        {PacketType::VIDEO, 1180, true},  {PacketType::VIDEO, 1181, false},

        {PacketType::FEC, 0, false},      {PacketType::FEC, 7, false},
        {PacketType::FEC, 8, true},       {PacketType::FEC, 1187, true},
        {PacketType::FEC, 1188, false},

        {PacketType::PROBE, 0, true},     {PacketType::PROBE, 1, false},
        // PROBE_ACK carries a 4 B echoed session id: only length 4 is valid.
        {PacketType::PROBE_ACK, 0, false}, {PacketType::PROBE_ACK, 1, false},
        {PacketType::PROBE_ACK, 4, true},
    };

    for (const PayloadCase& c : cases) {
        CommonHeader h = sample_header();
        h.type = c.type;
        h.payload_length = c.length;
        CHECK(multipath::validate_common_header(h) == c.valid);
    }
}

void test_boundary_header_buffer_limits() {
    const CommonHeader h = sample_header();

    uint8_t small[12] = {};
    CHECK(!multipath::encode_common_header(h, small, sizeof(small)));
    uint8_t exact[13] = {};
    CHECK(multipath::encode_common_header(h, exact, sizeof(exact)));

    CommonHeader out;
    CHECK(!multipath::decode_common_header(exact, sizeof(exact) - 1, out));
    CHECK(multipath::decode_common_header(exact, sizeof(exact), out));

    const FecHeader f = FecHeader{};
    uint8_t small_fec[6] = {};
    CHECK(!multipath::encode_fec_header(f, small_fec, sizeof(small_fec)));
    uint8_t exact_fec[7] = {};
    CHECK(multipath::encode_fec_header(f, exact_fec, sizeof(exact_fec)));
    FecHeader fout;
    CHECK(!multipath::decode_fec_header(exact_fec, sizeof(exact_fec) - 1, fout));
    CHECK(multipath::decode_fec_header(exact_fec, sizeof(exact_fec), fout));
}

void test_boundary_max_payloads() {
    static uint8_t data[multipath::MAX_UDP_PAYLOAD] = {};
    for (std::size_t i = 0; i < sizeof(data); ++i) {
        data[i] = static_cast<uint8_t>(i);
    }

    expect_roundtrip(PacketType::CTRL, data, 1);
    expect_roundtrip(PacketType::CTRL, data, multipath::MAX_CTRL_PAYLOAD);  // total 1200
    expect_roundtrip(PacketType::VIDEO, data, 1);
    expect_roundtrip(PacketType::VIDEO, data, multipath::MAX_VIDEO_PAYLOAD);  // total 1200
    expect_roundtrip(PacketType::FEC, data, 1);  // payload_length 8
    expect_roundtrip(PacketType::FEC, data, multipath::MAX_VIDEO_PAYLOAD);  // total 1200
}

void test_boundary_field_values() {
    const uint8_t data[2] = {0x12, 0x34};

    // link_id 0 and 7 are both valid and must survive encode -> decode.
    for (uint8_t link : {uint8_t{0}, uint8_t{7}}) {
        PacketSend p = make_send(PacketType::CTRL, data, sizeof(data));
        p.common_header.link_id = link;
        uint8_t buf[multipath::MAX_UDP_PAYLOAD] = {};
        CHECK(multipath::packet_encode(p, buf, sizeof(buf)));
        PacketView v;
        CHECK(multipath::packet_decode(
            buf, multipath::COMMON_HEADER_SIZE + p.common_header.payload_length, v));
        CHECK(v.common_header.link_id == link);
    }

    // max 32-bit sequence and session values
    PacketSend p = make_send(PacketType::CTRL, data, sizeof(data));
    p.common_header.type_seq = 0xFFFFFFFFu;
    p.common_header.session_id = 0xFFFFFFFFu;
    uint8_t buf[multipath::MAX_UDP_PAYLOAD] = {};
    CHECK(multipath::packet_encode(p, buf, sizeof(buf)));
    PacketView v;
    CHECK(multipath::packet_decode(
        buf, multipath::COMMON_HEADER_SIZE + p.common_header.payload_length, v));
    CHECK(v.common_header.type_seq == 0xFFFFFFFFu);
    CHECK(v.common_header.session_id == 0xFFFFFFFFu);

    // every legal FEC packet_count 1..4 round-trips
    for (uint8_t count = 1; count <= multipath::MAX_FEC_GROUP_SIZE; ++count) {
        expect_roundtrip(PacketType::FEC, data, sizeof(data), count);
    }
}

// ================================================================ 5. Robustness (Sanitizer)

// Arbitrary and truncated buffers must never be read out of bounds.
// Build with -DMULTIPATH_SANITIZE=ON to turn memory errors into test failures.
void test_sanitizer_arbitrary_and_truncated() {
    // Deterministic pseudo-random bytes fed to every decoder.
    uint32_t state = 0x12345678u;
    auto next_byte = [&state]() {
        state = state * 1664525u + 1013904223u;
        return static_cast<uint8_t>(state >> 24);
    };

    for (std::size_t iter = 0; iter < 500; ++iter) {
        const std::size_t len = iter % 64;
        uint8_t buf[64] = {};
        for (std::size_t i = 0; i < len; ++i) buf[i] = next_byte();

        PacketView v;
        (void)multipath::packet_decode(buf, len, v);
        CommonHeader h;
        (void)multipath::decode_common_header(buf, len, h);
        FecHeader f;
        (void)multipath::decode_fec_header(buf, len, f);
    }

    // Truncate a valid packet at every possible length: all must be rejected.
    const uint8_t data[4] = {1, 2, 3, 4};
    const PacketSend p = make_send(PacketType::CTRL, data, sizeof(data));
    uint8_t full[multipath::MAX_UDP_PAYLOAD] = {};
    CHECK(multipath::packet_encode(p, full, sizeof(full)));
    const std::size_t full_len = multipath::COMMON_HEADER_SIZE + p.common_header.payload_length;

    for (std::size_t len = 0; len < full_len; ++len) {
        PacketView v;
        CHECK(!multipath::packet_decode(full, len, v));
    }

    // Same for encoder capacity: every capacity below full_len must fail.
    for (std::size_t cap = 0; cap < full_len; ++cap) {
        uint8_t out[multipath::MAX_UDP_PAYLOAD] = {};
        CHECK(!multipath::packet_encode(p, out, cap));
    }
}

// ================================================================ 6. UDP loopback (P2.2)

// Port the kernel assigned to a socket bound with port 0.
uint16_t bound_port(const multipath::UdpTransport& sock) {
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (::getsockname(sock.get(), reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        return 0;
    }
    return ntohs(addr.sin_port);
}

void test_udp_loopback_send_recv() {
    multipath::UdpTransport server;
    multipath::UdpTransport client;
    CHECK(multipath::UdpTransport::create_udp(server));
    CHECK(multipath::UdpTransport::create_udp(client));
    CHECK(server.bind_ipv4("127.0.0.1", 0));  // port 0: kernel picks a free port
    CHECK(client.bind_ipv4("127.0.0.1", 0));

    const uint16_t server_port = bound_port(server);
    const uint16_t client_port = bound_port(client);
    CHECK(server_port != 0);
    CHECK(client_port != 0);

    // Short receive timeout so a missing datagram fails instead of hanging.
    timeval tv{};
    tv.tv_usec = 200 * 1000;
    CHECK(::setsockopt(server.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
    CHECK(::setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);

    // client -> server
    const uint8_t ping[] = {1, 2, 3, 4, 5};
    CHECK(client.send_to("127.0.0.1", server_port, ping, sizeof(ping)) ==
          static_cast<ssize_t>(sizeof(ping)));
    uint8_t buf[64] = {};
    sockaddr_in from{};
    CHECK(server.recv_from(buf, sizeof(buf), &from) == static_cast<ssize_t>(sizeof(ping)));
    CHECK(std::memcmp(buf, ping, sizeof(ping)) == 0);
    // recv_from also reports where the datagram came from.
    char from_ip[INET_ADDRSTRLEN] = {};
    CHECK(::inet_ntop(AF_INET, &from.sin_addr, from_ip, sizeof(from_ip)) != nullptr);
    CHECK(std::strcmp(from_ip, "127.0.0.1") == 0);
    CHECK(ntohs(from.sin_port) == client_port);

    // server -> client
    const uint8_t pong[] = {9, 8, 7};
    CHECK(server.send_to("127.0.0.1", client_port, pong, sizeof(pong)) ==
          static_cast<ssize_t>(sizeof(pong)));
    uint8_t reply[64] = {};
    CHECK(client.recv_from(reply, sizeof(reply)) == static_cast<ssize_t>(sizeof(pong)));
    CHECK(std::memcmp(reply, pong, sizeof(pong)) == 0);

    // Nothing pending: recv times out with EAGAIN/EWOULDBLOCK.
    CHECK(client.recv_from(reply, sizeof(reply)) == -1);
    CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
}

void test_udp_bind_to_device() {
    // Pinning to "lo" (SO_BINDTODEVICE) must still allow loopback traffic.
    multipath::UdpTransport sock;
    CHECK(multipath::UdpTransport::create_udp(sock));
    CHECK(sock.bind_to_device("lo"));
    CHECK(sock.bind_ipv4("127.0.0.1", 0));

    // Unknown interface -> ENODEV; empty/null name -> EINVAL; invalid fd -> EBADF.
    multipath::UdpTransport other;
    CHECK(multipath::UdpTransport::create_udp(other));
    CHECK(!other.bind_to_device("no_such_if0"));
    CHECK(errno == ENODEV);
    CHECK(!other.bind_to_device(""));
    CHECK(errno == EINVAL);
    CHECK(!other.bind_to_device(nullptr));
    CHECK(errno == EINVAL);

    multipath::UdpTransport closed;
    CHECK(!closed.bind_to_device("lo"));
    CHECK(errno == EBADF);
}

// ================================================================ 7. Protocol over UDP

// Encode a packet, send it through a real UDP socket (loopback), receive it,
// and decode the received bytes back into a PacketView.
void expect_udp_roundtrip(multipath::UdpTransport& server, multipath::UdpTransport& client,
                          uint16_t server_port, PacketType type,
                          const uint8_t* data, std::size_t data_size,
                          uint8_t fec_count = 2) {
    PacketSend sent = make_send(type, data, data_size, fec_count);
    sent.common_header.type_seq =
        0x10000000u + static_cast<uint32_t>(type);
    sent.common_header.link_id =
        static_cast<uint8_t>(static_cast<uint8_t>(type) % multipath::MAX_LINKS);

    uint8_t tx[multipath::MAX_UDP_PAYLOAD] = {};
    CHECK(multipath::packet_encode(sent, tx, sizeof(tx)));
    const std::size_t total =
        multipath::COMMON_HEADER_SIZE + sent.common_header.payload_length;

    CHECK(client.send_to("127.0.0.1", server_port, tx, total) ==
          static_cast<ssize_t>(total));

    uint8_t rx[2048] = {};
    sockaddr_in from{};
    const ssize_t received = server.recv_from(rx, sizeof(rx), &from);
    CHECK(received == static_cast<ssize_t>(total));
    if (received != static_cast<ssize_t>(total)) return;

    PacketView view;
    CHECK(multipath::packet_decode(rx, static_cast<std::size_t>(received), view));

    const CommonHeader& a = sent.common_header;
    const CommonHeader& b = view.common_header;
    CHECK(a.version == b.version);
    CHECK(a.type == b.type);
    CHECK(a.type_seq == b.type_seq);
    CHECK(a.link_id == b.link_id);
    CHECK(a.session_id == b.session_id);
    CHECK(a.payload_length == b.payload_length);
    CHECK(view.payload == rx + multipath::COMMON_HEADER_SIZE);

    const std::size_t extra =
        (type == PacketType::FEC) ? multipath::FEC_HEADER_SIZE : 0;
    if (type == PacketType::FEC) {
        CHECK(view.fec_header.has_value());
        CHECK(view.fec_header->base_seq == sent.fec_header->base_seq);
        CHECK(view.fec_header->packet_count == sent.fec_header->packet_count);
        CHECK(view.fec_header->length_xor == sent.fec_header->length_xor);
    } else {
        CHECK(!view.fec_header.has_value());
    }
    if (data_size > 0) {
        CHECK(std::memcmp(view.payload + extra, data, data_size) == 0);
    }
}

void test_protocol_over_udp() {
    multipath::UdpTransport server;
    multipath::UdpTransport client;
    CHECK(multipath::UdpTransport::create_udp(server));
    CHECK(multipath::UdpTransport::create_udp(client));
    CHECK(server.bind_ipv4("127.0.0.1", 0));
    CHECK(client.bind_ipv4("127.0.0.1", 0));
    const uint16_t server_port = bound_port(server);
    CHECK(server_port != 0);

    timeval tv{};
    tv.tv_usec = 200 * 1000;
    CHECK(::setsockopt(server.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);

    uint8_t payload[64] = {};
    for (std::size_t i = 0; i < sizeof(payload); ++i) {
        payload[i] = static_cast<uint8_t>(i);
    }

    expect_udp_roundtrip(server, client, server_port, PacketType::CTRL,
                         payload, sizeof(payload));
    expect_udp_roundtrip(server, client, server_port, PacketType::VIDEO,
                         payload, sizeof(payload));
    expect_udp_roundtrip(server, client, server_port, PacketType::FEC,
                         payload, sizeof(payload), 1);
    expect_udp_roundtrip(server, client, server_port, PacketType::FEC,
                         payload, sizeof(payload), 4);
    expect_udp_roundtrip(server, client, server_port, PacketType::PROBE,
                         nullptr, 0);
    const uint8_t probe_ack[4] = {0x01, 0x02, 0x03, 0x04};
    expect_udp_roundtrip(server, client, server_port, PacketType::PROBE_ACK,
                         probe_ack, sizeof(probe_ack));

    // Maximum-size datagrams (total UDP payload 1200 B) over loopback.
    static uint8_t max_payload[multipath::MAX_UDP_PAYLOAD] = {};
    for (std::size_t i = 0; i < sizeof(max_payload); ++i) {
        max_payload[i] = static_cast<uint8_t>(i);
    }
    expect_udp_roundtrip(server, client, server_port, PacketType::CTRL,
                         max_payload, multipath::MAX_CTRL_PAYLOAD);
    expect_udp_roundtrip(server, client, server_port, PacketType::VIDEO,
                         max_payload, multipath::MAX_VIDEO_PAYLOAD);
    expect_udp_roundtrip(server, client, server_port, PacketType::FEC,
                         max_payload, multipath::MAX_VIDEO_PAYLOAD, 4);

    // Truncated/bad wire data received from UDP must be rejected.
    const uint8_t short_packet[5] = {1, 1, 0, 0, 0};
    CHECK(client.send_to("127.0.0.1", server_port, short_packet,
                         sizeof(short_packet)) ==
          static_cast<ssize_t>(sizeof(short_packet)));
    uint8_t rx[64] = {};
    const ssize_t received = server.recv_from(rx, sizeof(rx));
    CHECK(received == static_cast<ssize_t>(sizeof(short_packet)));
    PacketView view;
    CHECK(!multipath::packet_decode(rx, static_cast<std::size_t>(
                                             received > 0 ? received : 0), view));
}

// ================================================================ 8. LinkManager (P2.5/P2.6)

// Test transport: records outgoing datagrams and gives LinkManager a valid
// epoll-able fd; recv() always reports "no data" (EAGAIN).
class FakeTransport final : public multipath::Transport {
public:
    FakeTransport() : fd_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
    ~FakeTransport() override { close(); }
    FakeTransport(const FakeTransport&) = delete;
    FakeTransport& operator=(const FakeTransport&) = delete;

    bool open() noexcept override { return fd_ >= 0; }
    void close() noexcept override {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }
    int fd() const noexcept override { return fd_; }
    bool send(const uint8_t* data, std::size_t len) noexcept override {
        if (!send_ok) {
            errno = EIO;
            return false;
        }
        sent.emplace_back(data, data + len);
        return true;
    }
    ssize_t recv(uint8_t*, std::size_t) noexcept override {
        errno = EAGAIN;
        return -1;
    }

    std::vector<std::vector<uint8_t>> sent;
    bool send_ok = true;

private:
    int fd_ = -1;
};

ProbeConfig probe_cfg_ms(uint64_t interval_ms, uint64_t timeout_ms,
                         double alpha = 0.125, double beta = 0.25) {
    ProbeConfig cfg;
    cfg.probe_interval_ns = interval_ms * 1'000'000ULL;
    cfg.probe_timeout_ns = timeout_ms * 1'000'000ULL;
    cfg.EWMA_alpha_rtt = alpha;
    cfg.EWMA_beta_diff = beta;
    return cfg;
}

// Wait long enough for the periodic timerfd to fire at least once.
void sleep_tick(uint64_t interval_ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms + 2));
}

FakeTransport* add_fake_link(LinkManager& lm, uint8_t link_id = 0) {
    auto transport = std::make_unique<FakeTransport>();
    FakeTransport* raw = transport.get();
    CHECK(lm.add_link(link_id, std::move(transport)));
    return raw;
}

LinkStatus status_of(const LinkManager& lm, uint8_t link_id) {
    LinkStatus st{};
    CHECK(lm.get_link_status(link_id, st));
    return st;
}

uint32_t last_probe_seq(const FakeTransport& transport) {
    CHECK(!transport.sent.empty());
    if (transport.sent.empty()) return 0;
    CommonHeader h{};
    CHECK(multipath::decode_common_header(transport.sent.back().data(),
                                          transport.sent.back().size(), h));
    CHECK(h.type == PacketType::PROBE);
    return h.type_seq;
}

// Encode a PROBE_ACK and feed it to LinkManager::recv_packet().
void send_probe_ack(LinkManager& lm, uint32_t seq, uint8_t link_id,
                    uint32_t peer_session, uint32_t echoed_session) {
    uint8_t payload[multipath::PROBE_ACK_PAYLOAD_SIZE] = {};
    CHECK(multipath::write_uint32(payload, echoed_session));

    PacketSend send{};
    send.common_header.version = multipath::PROTOCOL_VERSION;
    send.common_header.type = PacketType::PROBE_ACK;
    send.common_header.type_seq = seq;
    send.common_header.link_id = link_id;
    send.common_header.session_id = peer_session;
    send.common_header.payload_length = multipath::PROBE_ACK_PAYLOAD_SIZE;
    send.data = payload;
    send.data_size = sizeof(payload);

    uint8_t buf[multipath::COMMON_HEADER_SIZE + multipath::PROBE_ACK_PAYLOAD_SIZE] = {};
    CHECK(multipath::packet_encode(send, buf, sizeof(buf)));
    PacketView view;
    CHECK(multipath::packet_decode(buf, sizeof(buf), view));
    CHECK(lm.recv_packet(link_id, view));
}

// Run LinkManager construction in a child process to observe config rejection
// (invalid config calls std::exit(EXIT_FAILURE)).
int child_linkmanager_exit_code(const ProbeConfig& cfg) {
    std::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }
        LinkManager lm(0x1234u, cfg);
        (void)lm;
        ::_exit(0);
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void test_linkmanager_ewma_config_validation() {
    ProbeConfig cfg = probe_cfg_ms(100, 300);
    CHECK(child_linkmanager_exit_code(cfg) == 0);

    cfg = probe_cfg_ms(100, 300);
    cfg.EWMA_alpha_rtt = std::numeric_limits<double>::quiet_NaN();
    CHECK(child_linkmanager_exit_code(cfg) == 1);

    cfg = probe_cfg_ms(100, 300);
    cfg.EWMA_beta_diff = std::numeric_limits<double>::quiet_NaN();
    CHECK(child_linkmanager_exit_code(cfg) == 1);

    cfg = probe_cfg_ms(100, 300);
    cfg.EWMA_alpha_rtt = 0.0;
    CHECK(child_linkmanager_exit_code(cfg) == 1);

    cfg = probe_cfg_ms(100, 300);
    cfg.EWMA_beta_diff = 1.0001;
    CHECK(child_linkmanager_exit_code(cfg) == 1);

    cfg = probe_cfg_ms(100, 300);
    cfg.EWMA_alpha_rtt = 1.0;
    cfg.EWMA_beta_diff = 1.0;
    CHECK(child_linkmanager_exit_code(cfg) == 0);
}

void test_linkmanager_threshold_config_validation() {
    const ProbeConfig base = probe_cfg_ms(100, 300);
    ProbeConfig cfg = base;

    // Consecutive timeout thresholds: degrade >= 1 and down > degrade.
    cfg = base;
    cfg.degrade_on_consecutive_timeouts = 0;
    CHECK(child_linkmanager_exit_code(cfg) == 1);
    cfg = base;
    cfg.degrade_on_consecutive_timeouts = 5;
    cfg.down_on_consecutive_timeouts = 5;
    CHECK(child_linkmanager_exit_code(cfg) == 1);

    // Loss thresholds: all in [0, 1], recover < degrade < down, NaN rejected.
    cfg = base;
    cfg.recover_loss_rate = 0.2;
    cfg.degrade_on_loss_rate = 0.2;
    CHECK(child_linkmanager_exit_code(cfg) == 1);
    cfg = base;
    cfg.degrade_on_loss_rate = 0.7;
    cfg.down_on_loss_rate = 0.6;
    CHECK(child_linkmanager_exit_code(cfg) == 1);
    cfg = base;
    cfg.degrade_on_loss_rate = 1.2;
    CHECK(child_linkmanager_exit_code(cfg) == 1);
    cfg = base;
    cfg.recover_loss_rate = std::numeric_limits<double>::quiet_NaN();
    CHECK(child_linkmanager_exit_code(cfg) == 1);

    // RTT thresholds: 0 < recover < degrade < probe_timeout_ms, NaN rejected.
    cfg = base;
    cfg.recover_on_rtt_ms = 200.0;
    cfg.degrade_on_rtt_ms = 150.0;
    CHECK(child_linkmanager_exit_code(cfg) == 1);
    cfg = base;
    cfg.degrade_on_rtt_ms = 300.0;  // must be strictly below timeout (300 ms)
    CHECK(child_linkmanager_exit_code(cfg) == 1);
    cfg = base;
    cfg.degrade_on_rtt_ms = std::numeric_limits<double>::quiet_NaN();
    CHECK(child_linkmanager_exit_code(cfg) == 1);

    // Jitter thresholds: 0 <= recover < degrade, degrade > 0, NaN rejected.
    cfg = base;
    cfg.recover_on_jitter_ms = 30.0;
    cfg.degrade_on_jitter_ms = 30.0;
    CHECK(child_linkmanager_exit_code(cfg) == 1);
    cfg = base;
    cfg.degrade_on_jitter_ms = 0.0;
    CHECK(child_linkmanager_exit_code(cfg) == 1);
    cfg = base;
    cfg.recover_on_jitter_ms = std::numeric_limits<double>::quiet_NaN();
    CHECK(child_linkmanager_exit_code(cfg) == 1);
}

void test_linkmanager_session_and_send_failure() {
    LinkManager auto_session(0, probe_cfg_ms(100, 300));
    CHECK(auto_session.session_id() != 0);

    LinkManager lm(0x1234u, probe_cfg_ms(1, 10000));
    FakeTransport* t = add_fake_link(lm, 0);

    LinkStatus st = status_of(lm, 0);
    CHECK(st.state == LinkState::Down);
    CHECK(st.probes_sent == 0);

    // Failed send must not create a pending probe or advance the sequence.
    t->send_ok = false;
    sleep_tick(1);
    lm.on_timer();
    st = status_of(lm, 0);
    CHECK(st.probes_sent == 0);
    CHECK(t->sent.empty());

    t->send_ok = true;
    sleep_tick(1);
    lm.on_timer();
    st = status_of(lm, 0);
    CHECK(st.probes_sent == 1);
    CHECK(t->sent.size() == 1);
    CHECK(last_probe_seq(*t) == 0);
}

void test_linkmanager_probe_ack_and_rtt() {
    LinkManager lm(0x1234u, probe_cfg_ms(1, 10000));
    FakeTransport* t = add_fake_link(lm, 0);

    sleep_tick(1);
    lm.on_timer();
    CHECK(t->sent.size() == 1);
    const uint32_t seq = last_probe_seq(*t);
    CHECK(seq == 0);

    CommonHeader probe_h{};
    CHECK(multipath::decode_common_header(t->sent.back().data(),
                                          t->sent.back().size(), probe_h));
    CHECK(probe_h.type == PacketType::PROBE);
    CHECK(probe_h.link_id == 0);
    CHECK(probe_h.session_id == 0x1234u);
    CHECK(probe_h.payload_length == 0);

    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    send_probe_ack(lm, seq, 0, 0xAAAA5555u, 0x1234u);
    LinkStatus st = status_of(lm, 0);
    CHECK(st.state == LinkState::Active);
    CHECK(st.probes_sent == 1);
    CHECK(st.acks_received == 1);
    CHECK(st.probes_lost == 0);
    CHECK(st.consecutive_timeouts == 0);
    CHECK(st.rtt_ms > 0.0);
    CHECK(st.jitter_ms == 0.0);
    CHECK(st.packet_loss_rate == 0.0);
    CHECK(st.duplicate_acks == 0);
}

void test_linkmanager_ack_rejections() {
    LinkManager lm(0x2222u, probe_cfg_ms(1, 10000));
    FakeTransport* t = add_fake_link(lm, 0);

    sleep_tick(1);
    lm.on_timer();
    const uint32_t seq = last_probe_seq(*t);

    // Wrong echoed session id (e.g. ACK from before our restart): ignored.
    send_probe_ack(lm, seq, 0, 0x9999u, 0xDEADu);
    LinkStatus st = status_of(lm, 0);
    CHECK(st.acks_received == 0);
    CHECK(st.duplicate_acks == 0);
    CHECK(st.state == LinkState::Down);

    // Malformed ACK payload length: ignored without touching counters.
    uint8_t dummy_payload[multipath::PROBE_ACK_PAYLOAD_SIZE] = {};
    PacketView malformed{};
    malformed.common_header.version = multipath::PROTOCOL_VERSION;
    malformed.common_header.type = PacketType::PROBE_ACK;
    malformed.common_header.type_seq = seq;
    malformed.common_header.link_id = 0;
    malformed.common_header.session_id = 0x9999u;
    malformed.common_header.payload_length = 0;
    malformed.payload = dummy_payload;
    CHECK(lm.recv_packet(0, malformed));
    st = status_of(lm, 0);
    CHECK(st.acks_received == 0);
    CHECK(st.duplicate_acks == 0);

    // Unknown sequence -> duplicate_acks only.
    send_probe_ack(lm, seq + 100, 0, 0x9999u, 0x2222u);
    st = status_of(lm, 0);
    CHECK(st.acks_received == 0);
    CHECK(st.duplicate_acks == 1);
    CHECK(st.state == LinkState::Down);

    // Matching ACK consumes the pending probe.
    send_probe_ack(lm, seq, 0, 0x9999u, 0x2222u);
    st = status_of(lm, 0);
    CHECK(st.acks_received == 1);
    CHECK(st.duplicate_acks == 1);
    CHECK(st.probes_lost == 0);
    CHECK(st.state == LinkState::Active);

    // Replaying the same ACK now has no pending probe -> duplicate_acks.
    send_probe_ack(lm, seq, 0, 0x9999u, 0x2222u);
    st = status_of(lm, 0);
    CHECK(st.acks_received == 1);
    CHECK(st.duplicate_acks == 2);
    CHECK(st.state == LinkState::Active);
}

void test_linkmanager_peer_restart() {
    LinkManager lm(0x1000u, probe_cfg_ms(1, 10000));
    FakeTransport* t = add_fake_link(lm, 0);

    sleep_tick(1);
    lm.on_timer();
    send_probe_ack(lm, last_probe_seq(*t), 0, 0xAAAAu, 0x1000u);
    LinkStatus st = status_of(lm, 0);
    CHECK(st.state == LinkState::Active);
    CHECK(st.acks_received == 1);

    sleep_tick(1);
    lm.on_timer();
    const uint32_t seq2 = last_probe_seq(*t);
    CHECK(seq2 == 1);
    sleep_tick(1);

    // ACK from a restarted peer (new session id) resets link statistics.
    send_probe_ack(lm, seq2, 0, 0xBBBBu, 0x1000u);
    st = status_of(lm, 0);
    CHECK(st.state == LinkState::Active);
    CHECK(st.probes_sent == 1);
    CHECK(st.acks_received == 1);
    CHECK(st.probes_lost == 0);
    CHECK(st.duplicate_acks == 0);
    CHECK(st.consecutive_timeouts == 0);
    CHECK(st.rtt_ms > 0.0);
    CHECK(st.jitter_ms == 0.0);
    CHECK(st.packet_loss_rate == 0.0);
}

void test_linkmanager_ewma_update() {
    LinkManager lm(0x3333u, probe_cfg_ms(1, 10000, 0.5, 0.5));
    FakeTransport* t = add_fake_link(lm, 0);

    sleep_tick(1);
    lm.on_timer();
    send_probe_ack(lm, last_probe_seq(*t), 0, 0x4444u, 0x3333u);
    const LinkStatus s1 = status_of(lm, 0);
    CHECK(s1.acks_received == 1);
    CHECK(s1.jitter_ms == 0.0);
    CHECK(s1.rtt_ms > 0.0);

    sleep_tick(1);
    lm.on_timer();
    const uint32_t seq1 = last_probe_seq(*t);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    send_probe_ack(lm, seq1, 0, 0x4444u, 0x3333u);

    const LinkStatus s2 = status_of(lm, 0);
    CHECK(s2.acks_received == 2);
    CHECK(s2.rtt_ms > s1.rtt_ms);
    CHECK(s2.jitter_ms > 0.0);
    // With alpha = beta = 0.5: |rtt2 - rtt1| == jitter2 (up to rounding).
    CHECK(std::fabs(std::fabs(s2.rtt_ms - s1.rtt_ms) - s2.jitter_ms) < 1e-6);
}

void test_linkmanager_loss_window() {
    // Short timeout (2 ms) so each 3 ms tick expires a probe; keep RTT
    // thresholds valid for that short timeout so only loss triggers state.
    ProbeConfig cfg = probe_cfg_ms(1, 2);
    cfg.recover_on_rtt_ms = 1.2;
    cfg.degrade_on_rtt_ms = 1.8;
    LinkManager lm(0x5555u, cfg);
    FakeTransport* t = add_fake_link(lm, 0);

    // 21 timer ticks: first sends a probe, next 20 expire it -> 20 losses.
    uint32_t seq = 0;
    for (int i = 0; i < 21; ++i) {
        sleep_tick(1);
        lm.on_timer();
        seq = last_probe_seq(*t);
    }
    LinkStatus st = status_of(lm, 0);
    CHECK(st.probes_sent == 21);
    CHECK(st.probes_lost == 20);
    CHECK(st.acks_received == 0);
    CHECK(st.packet_loss_rate == 1.0);
    CHECK(st.state == LinkState::Down);

    // One ACK enters the 20-sample window: 19 old losses + 1 success = 0.95.
    // The full window is already over down_on_loss_rate -> stays Down.
    send_probe_ack(lm, seq, 0, 0x6666u, 0x5555u);
    st = status_of(lm, 0);
    CHECK(st.acks_received == 1);
    CHECK(st.probes_lost == 20);
    CHECK(std::fabs(st.packet_loss_rate - 0.95) < 1e-12);
    CHECK(st.state == LinkState::Down);

    // 19 more ACKs evict old losses; loss-rate hysteresis:
    // 12/20 (.60) Down -> 11/20 (.55) Degraded -> ... -> 1/20 (.05) Active.
    for (int i = 0; i < 19; ++i) {
        sleep_tick(1);
        lm.on_timer();
        seq = last_probe_seq(*t);
        send_probe_ack(lm, seq, 0, 0x6666u, 0x5555u);
        st = status_of(lm, 0);
        if (i == 6) CHECK(st.state == LinkState::Down);      // 12/20 = 0.60
        if (i == 7) CHECK(st.state == LinkState::Degraded);  // 11/20 = 0.55
        if (i == 16) CHECK(st.state == LinkState::Degraded); // 2/20 = 0.10 (needs < 0.10 to recover)
        if (i == 17) CHECK(st.state == LinkState::Active);   // 1/20 = 0.05
    }
    st = status_of(lm, 0);
    CHECK(st.probes_sent == 40);
    CHECK(st.acks_received == 20);
    CHECK(st.probes_lost == 20);
    CHECK(st.packet_loss_rate == 0.0);
    CHECK(st.state == LinkState::Active);
}

void test_linkmanager_state_thresholds_and_recovery() {
    ProbeConfig cfg = probe_cfg_ms(1, 2);  // default consecutive thresholds: 3 / 5
    cfg.recover_on_rtt_ms = 1.2;
    cfg.degrade_on_rtt_ms = 1.8;
    LinkManager lm(0x7777u, cfg);
    FakeTransport* t = add_fake_link(lm, 0);

    // Establish a peer -> Active.
    sleep_tick(1);
    lm.on_timer();
    send_probe_ack(lm, last_probe_seq(*t), 0, 0x8888u, 0x7777u);
    LinkStatus st = status_of(lm, 0);
    CHECK(st.state == LinkState::Active);
    CHECK(st.acks_received == 1);
    CHECK(st.consecutive_timeouts == 0);

    // Next tick sends seq 1 (no pending -> no timeout).
    sleep_tick(1);
    lm.on_timer();
    CHECK(last_probe_seq(*t) == 1);

    struct Expect {
        uint32_t consecutive;
        LinkState state;
    };
    const Expect expectations[] = {
        {1, LinkState::Active},   {2, LinkState::Active},
        {3, LinkState::Degraded}, {4, LinkState::Degraded},
        {5, LinkState::Down},
    };
    for (const Expect& e : expectations) {
        sleep_tick(1);
        lm.on_timer();
        st = status_of(lm, 0);
        CHECK(st.consecutive_timeouts == e.consecutive);
        CHECK(st.state == e.state);
    }

    // ACK for the pending probe clears consecutive_timeouts, but the window
    // now has 7 samples with 5 losses (loss ~0.71): below kMinLossSamples(10)
    // so loss triggers are off, and not < recover_loss_rate -> a Down link is
    // lifted to Degraded first, not directly to Active.
    const uint32_t pending_seq = last_probe_seq(*t);
    CHECK(pending_seq == 6);
    send_probe_ack(lm, pending_seq, 0, 0x8888u, 0x7777u);
    st = status_of(lm, 0);
    CHECK(st.state == LinkState::Degraded);
    CHECK(st.consecutive_timeouts == 0);
    CHECK(st.acks_received == 2);
    CHECK(st.probes_lost == 5);
    CHECK(st.probes_sent == 7);

    // Keep receiving ACKs: old losses are evicted from the window, and only
    // when loss rate drops below recover_loss_rate (< 0.10) does the link
    // return to Active.
    constexpr int kExtraAcks = 18;
    for (int i = 0; i < kExtraAcks; ++i) {
        sleep_tick(1);
        lm.on_timer();
        send_probe_ack(lm, last_probe_seq(*t), 0, 0x8888u, 0x7777u);
        if (i == kExtraAcks - 2) {
            st = status_of(lm, 0);
            CHECK(st.state == LinkState::Degraded); // 2/20 lost = 0.10, needs < 0.10
        }
    }
    st = status_of(lm, 0);
    CHECK(st.state == LinkState::Active); // 1/20 lost = 0.05
    CHECK(st.consecutive_timeouts == 0);
    CHECK(st.acks_received == 2 + kExtraAcks);
    CHECK(st.probes_sent == 7 + kExtraAcks);
    CHECK(st.probes_lost == 5);
}

void test_linkmanager_rtt_jitter_thresholds() {
    ProbeConfig cfg = probe_cfg_ms(1, 10000, 1.0, 1.0);
    cfg.degrade_on_rtt_ms = 20.0;
    cfg.recover_on_rtt_ms = 5.0;
    cfg.degrade_on_jitter_ms = 20.0;
    cfg.recover_on_jitter_ms = 15.0;
    LinkManager lm(0x9999u, cfg);
    FakeTransport* t = add_fake_link(lm, 0);

    // Fast ACK establishes peer and stays Active.
    sleep_tick(1);
    lm.on_timer();
    send_probe_ack(lm, last_probe_seq(*t), 0, 0xAAAAu, 0x9999u);
    LinkStatus st = status_of(lm, 0);
    CHECK(st.state == LinkState::Active);
    CHECK(st.rtt_ms < cfg.recover_on_rtt_ms);

    // Slow ACK (~30 ms) pushes RTT/jitter over degrade thresholds.
    sleep_tick(1);
    lm.on_timer();
    const uint32_t slow_seq = last_probe_seq(*t);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    send_probe_ack(lm, slow_seq, 0, 0xAAAAu, 0x9999u);
    st = status_of(lm, 0);
    CHECK(st.state == LinkState::Degraded);
    CHECK(st.rtt_ms >= cfg.degrade_on_rtt_ms);
    CHECK(st.jitter_ms >= cfg.degrade_on_jitter_ms);

    // First fast ACK drops RTT but jitter is still high -> stays Degraded.
    sleep_tick(1);
    lm.on_timer();
    send_probe_ack(lm, last_probe_seq(*t), 0, 0xAAAAu, 0x9999u);
    st = status_of(lm, 0);
    CHECK(st.state == LinkState::Degraded);
    CHECK(st.rtt_ms < cfg.recover_on_rtt_ms);

    // Second fast ACK brings jitter below threshold -> recover Active.
    sleep_tick(1);
    lm.on_timer();
    send_probe_ack(lm, last_probe_seq(*t), 0, 0xAAAAu, 0x9999u);
    st = status_of(lm, 0);
    CHECK(st.state == LinkState::Active);
    CHECK(st.jitter_ms < cfg.recover_on_jitter_ms);
}

void test_linkmanager_routing_and_probe_reply() {
    LinkManager lm(0x1357u, probe_cfg_ms(1, 10000));
    FakeTransport* t = add_fake_link(lm, 0);

    int calls = 0;
    uint8_t got_link = 0xFF;
    lm.set_packet_handler([&](uint8_t link_id, const PacketView&) {
        ++calls;
        got_link = link_id;
    });

    uint8_t payload[4] = {1, 2, 3, 4};
    PacketView ctrl{};
    ctrl.common_header.type = PacketType::CTRL;
    ctrl.common_header.payload_length = sizeof(payload);
    ctrl.payload = payload;
    CHECK(lm.recv_packet(0, ctrl));
    CHECK(calls == 1);
    CHECK(got_link == 0);
    CHECK(!lm.recv_packet(3, ctrl));  // unregistered link
    CHECK(calls == 1);

    // Inbound PROBE must be answered with PROBE_ACK and not hit the handler.
    uint8_t probe_buf[multipath::COMMON_HEADER_SIZE] = {};
    PacketSend probe{};
    probe.common_header.version = multipath::PROTOCOL_VERSION;
    probe.common_header.type = PacketType::PROBE;
    probe.common_header.type_seq = 77;
    probe.common_header.link_id = 0;
    probe.common_header.session_id = 0x2468ACE0u;
    probe.common_header.payload_length = 0;
    CHECK(multipath::packet_encode(probe, probe_buf, sizeof(probe_buf)));
    PacketView probe_view;
    CHECK(multipath::packet_decode(probe_buf, sizeof(probe_buf), probe_view));
    CHECK(lm.recv_packet(0, probe_view));
    CHECK(calls == 1);

    CHECK(t->sent.size() == 1);
    const std::vector<uint8_t>& ack = t->sent.back();
    CHECK(ack.size() == multipath::COMMON_HEADER_SIZE + multipath::PROBE_ACK_PAYLOAD_SIZE);
    CommonHeader ack_h{};
    CHECK(multipath::decode_common_header(ack.data(), ack.size(), ack_h));
    CHECK(ack_h.type == PacketType::PROBE_ACK);
    CHECK(ack_h.type_seq == 77);
    CHECK(ack_h.link_id == 0);
    CHECK(ack_h.session_id == 0x1357u);
    CHECK(ack_h.payload_length == multipath::PROBE_ACK_PAYLOAD_SIZE);
    uint32_t echoed = 0;
    CHECK(multipath::read_uint32(ack.data() + multipath::COMMON_HEADER_SIZE, echoed));
    CHECK(echoed == 0x2468ACE0u);

    const LinkStatus st = status_of(lm, 0);
    CHECK(st.state == LinkState::Down);
    CHECK(st.probes_sent == 0);
    CHECK(st.probes_lost == 0);
    CHECK(st.acks_received == 0);
}

void test_linkmanager_remove_link_and_get_state() {
    LinkManager lm(0x1234u, probe_cfg_ms(1, 10000));

    // Validation failures return false, EINVAL, and leave `out` unchanged.
    LinkState state = LinkState::Degraded;
    errno = 0;
    CHECK(!lm.get_link_state(0, state)); // valid index, unregistered
    CHECK(errno == EINVAL);
    CHECK(state == LinkState::Degraded);
    errno = 0;
    CHECK(!lm.get_link_state(static_cast<uint8_t>(multipath::MAX_LINKS), state));
    CHECK(errno == EINVAL);
    CHECK(state == LinkState::Degraded);
    errno = 0;
    CHECK(!lm.get_link_state(255, state));
    CHECK(errno == EINVAL);
    CHECK(state == LinkState::Degraded);

    CHECK(!lm.remove_link(0));
    CHECK(errno == EINVAL);
    errno = 0;
    CHECK(!lm.remove_link(static_cast<uint8_t>(multipath::MAX_LINKS)));
    CHECK(errno == EINVAL);

    FakeTransport* t1 = add_fake_link(lm, 1);
    errno = 0;
    CHECK(lm.get_link_state(1, state));
    CHECK(errno == 0);
    CHECK(state == LinkState::Down);
    CHECK(lm.peer_session_id(static_cast<uint8_t>(multipath::MAX_LINKS)) == 0);
    CHECK(lm.peer_session_id(255) == 0);

    sleep_tick(1);
    lm.on_timer();
    send_probe_ack(lm, last_probe_seq(*t1), 1, 0xAAAAu, 0x1234u);
    CHECK(lm.get_link_state(1, state));
    CHECK(state == LinkState::Active);
    CHECK(lm.peer_session_id(1) == 0xAAAAu);

    // Remove an active link: fd is removed from epoll, state is reset, slot frees.
    CHECK(lm.remove_link(1));
    errno = 0;
    state = LinkState::Active;
    CHECK(!lm.get_link_state(1, state));
    CHECK(errno == EINVAL);
    CHECK(state == LinkState::Active); // unchanged on failure
    LinkStatus removed_status{};
    CHECK(!lm.get_link_status(1, removed_status));
    PacketSend dummy{};
    CHECK(!lm.send_packet(1, dummy));
    CHECK(lm.peer_session_id(1) == 0);
    errno = 0;
    CHECK(!lm.remove_link(1));
    CHECK(errno == EINVAL);

    // The same slot can be registered again with fresh default state.
    FakeTransport* t1b = add_fake_link(lm, 1);
    (void)t1b;
    errno = 0;
    state = LinkState::Degraded;
    CHECK(lm.get_link_state(1, state));
    CHECK(errno == 0);
    CHECK(state == LinkState::Down);
    LinkStatus readded{};
    CHECK(lm.get_link_status(1, readded));
    CHECK(readded.state == LinkState::Down);
    CHECK(readded.probes_sent == 0);
    CHECK(readded.acks_received == 0);
    CHECK(readded.probes_lost == 0);
    CHECK(lm.peer_session_id(1) == 0);

    // Removing one link must not disturb another registered link.
    FakeTransport* t0 = add_fake_link(lm, 0);
    sleep_tick(1);
    lm.on_timer();
    send_probe_ack(lm, last_probe_seq(*t0), 0, 0xBBBBu, 0x1234u);
    CHECK(lm.get_link_state(0, state));
    CHECK(state == LinkState::Active);
    CHECK(lm.remove_link(0));
    errno = 0;
    state = LinkState::Active;
    CHECK(!lm.get_link_state(0, state));
    CHECK(errno == EINVAL);
    CHECK(state == LinkState::Active);
    errno = 0;
    CHECK(lm.get_link_state(1, state));
    CHECK(errno == 0);
    CHECK(state == LinkState::Down);
    CHECK(lm.remove_link(1));
    CHECK(!lm.remove_link(1));
}

void test_linkmanager_link_caps() {
    CHECK(multipath::kCapNone == 0);
    CHECK(multipath::kCapCtrl == 1);
    CHECK(multipath::kCapVideo == 2);
    CHECK(multipath::kCapFec == 4);
    CHECK(multipath::kCapAll == 7);

    LinkManager lm(0x1234u, probe_cfg_ms(1, 10000));

    // Default add_link keeps existing callers working and exports kCapAll.
    FakeTransport* t0 = add_fake_link(lm, 0);
    (void)t0;
    multipath::LinkSnapshot default_snap{};
    CHECK(lm.get_link_status(0, default_snap));
    CHECK(default_snap.caps == multipath::kCapAll);

    // Explicit caps are stored in the slot and exported via snapshot.
    auto t1 = std::make_unique<FakeTransport>();
    FakeTransport* raw1 = t1.get();
    CHECK(lm.add_link(1, std::move(t1),
                      static_cast<uint8_t>(multipath::kCapVideo |
                                           multipath::kCapFec)));
    LinkStatus explicit_snap{};
    CHECK(lm.get_link_status(1, explicit_snap));
    CHECK(explicit_snap.caps ==
          static_cast<uint8_t>(multipath::kCapVideo | multipath::kCapFec));

    // Static caps do not change probing/link state.
    LinkState state = LinkState::Active;
    CHECK(lm.get_link_state(1, state));
    CHECK(state == LinkState::Down);
    sleep_tick(1);
    lm.on_timer();
    send_probe_ack(lm, last_probe_seq(*raw1), 1, 0xAAAAu, 0x1234u);
    CHECK(lm.get_link_state(1, state));
    CHECK(state == LinkState::Active);
    CHECK(lm.get_link_status(1, explicit_snap));
    CHECK(explicit_snap.caps ==
          static_cast<uint8_t>(multipath::kCapVideo | multipath::kCapFec));

    // remove_link resets the slot's caps; re-adding uses the requested caps.
    CHECK(lm.remove_link(1));
    errno = 0;
    CHECK(!lm.get_link_status(1, explicit_snap));
    CHECK(errno == EINVAL);
    CHECK(explicit_snap.caps ==
          static_cast<uint8_t>(multipath::kCapVideo | multipath::kCapFec));

    auto t1b = std::make_unique<FakeTransport>();
    CHECK(lm.add_link(1, std::move(t1b), multipath::kCapCtrl));
    LinkStatus readded{};
    CHECK(lm.get_link_status(1, readded));
    CHECK(readded.caps == multipath::kCapCtrl);
    CHECK(lm.remove_link(1));
    CHECK(lm.remove_link(0));
}

// ================================================================ 9. DedupWindow (P3 control dedup)

static_assert(noexcept(std::declval<DedupWindow&>().accept(0u)),
              "DedupWindow::accept() must be noexcept");
static_assert(noexcept(std::declval<const DedupWindow&>().max_seq()),
              "DedupWindow::max_seq() must be noexcept");

void test_dedup_initial_state_and_reset() {
    DedupWindow w;
    CHECK(w.max_seq() == 0);

    // Empty window is a sentinel (bitmap == 0), so the first seq is always
    // accepted, including seq 0 (the same value as the default max_seq) and
    // the top of the uint32 range.
    CHECK(w.accept(0));
    CHECK(w.max_seq() == 0);
    CHECK(!w.accept(0));

    DedupWindow high;
    CHECK(high.accept(0xFFFFFFFFu));
    CHECK(high.max_seq() == 0xFFFFFFFFu);
    CHECK(!high.accept(0xFFFFFFFFu));

    DedupWindow fresh;
    CHECK(fresh.accept(42));
    CHECK(fresh.max_seq() == 42);

    // reset() returns to the empty sentinel: max_seq clears and old state is
    // forgotten, so the same sequence is accepted again.
    CHECK(fresh.accept(41));
    fresh.reset();
    CHECK(fresh.max_seq() == 0);
    CHECK(fresh.accept(41));
    CHECK(!fresh.accept(41));
    CHECK(fresh.max_seq() == 41);

    // Repeated reset() is idempotent and the next first accept can be any seq.
    fresh.reset();
    fresh.reset();
    CHECK(fresh.max_seq() == 0);
    CHECK(fresh.accept(0));
    CHECK(fresh.max_seq() == 0);
    CHECK(!fresh.accept(0));

    DedupWindow unused;
    unused.reset();
    CHECK(unused.max_seq() == 0);
    CHECK(unused.accept(0xFFFFFFFFu));
    CHECK(unused.max_seq() == 0xFFFFFFFFu);
}

void test_dedup_duplicates_and_monotonic_advance() {
    DedupWindow w;
    CHECK(w.accept(100));
    CHECK(w.max_seq() == 100);
    CHECK(!w.accept(100));
    CHECK(!w.accept(100));
    CHECK(w.max_seq() == 100);

    // Every next sequential seq is new and advances max_seq.
    for (uint32_t seq = 101; seq <= 164; ++seq) {
        CHECK(w.accept(seq));
        CHECK(w.max_seq() == seq);
        CHECK(!w.accept(seq));
    }

    // Window now covers [101, 164]; 101 is the oldest in-window entry
    // (offset 63) and 100 is both seen and 64 behind.
    CHECK(!w.accept(100));
    CHECK(!w.accept(101));
    CHECK(w.max_seq() == 164);

    // Two instances do not share state.
    DedupWindow a;
    DedupWindow b;
    CHECK(a.accept(7));
    CHECK(b.max_seq() == 0);
    CHECK(b.accept(7));
    CHECK(!a.accept(7));
    CHECK(!b.accept(7));
}

void test_dedup_backward_window_offsets() {
    // Offsets 1..63 behind max are inside the window: first copy accepted,
    // duplicates rejected, and max_seq never moves backward.
    for (uint32_t offset = 1; offset <= 63; ++offset) {
        DedupWindow w;
        CHECK(w.accept(1000));
        const uint32_t seq = 1000u - offset;
        CHECK(w.accept(seq));
        CHECK(w.max_seq() == 1000);
        CHECK(!w.accept(seq));
        CHECK(!w.accept(1000));
        CHECK(w.max_seq() == 1000);
    }

    // Offset 64 and beyond is outside the window: rejected without changing
    // state or marking any in-window bit.
    DedupWindow w;
    CHECK(w.accept(1000));
    CHECK(!w.accept(1000u - 64u));
    CHECK(!w.accept(1000u - 65u));
    CHECK(!w.accept(0));
    CHECK(w.max_seq() == 1000);
    CHECK(w.accept(1000u - 63u));
    CHECK(!w.accept(1000u - 63u));
    CHECK(!w.accept(1000u - 64u));
    CHECK(w.max_seq() == 1000);
}

void test_dedup_forward_jump_offsets() {
    // Forward jumps of 1..63 shift the bitmap and set only the new top bit.
    for (uint32_t jump = 1; jump <= 63; ++jump) {
        DedupWindow w;
        CHECK(w.accept(1000));
        const uint32_t next = 1000u + jump;
        CHECK(w.accept(next));
        CHECK(w.max_seq() == next);
        CHECK(!w.accept(next));        // duplicate of the new max
        CHECK(!w.accept(1000));        // old max stays tracked at offset jump
        const bool offset1_unseen = (jump > 1);
        CHECK(w.accept(next - 1u) == offset1_unseen);
        CHECK(!w.accept(next - 1u));
        CHECK(w.max_seq() == next);
    }

    // Shifting by 62 moves a previously seen bit 1 (offset 1) to bit 63, so
    // that old sequence is still known at exactly the window boundary.
    DedupWindow shift_in;
    CHECK(shift_in.accept(1000));
    CHECK(shift_in.accept(999));
    CHECK(shift_in.accept(1062));  // diff 62
    CHECK(shift_in.max_seq() == 1062);
    CHECK(!shift_in.accept(999));  // now offset 63, still seen
    CHECK(!shift_in.accept(1000)); // offset 62, seen
    CHECK(shift_in.accept(1061));  // offset 1, unseen
    CHECK(!shift_in.accept(1061));

    // Shifting by 63 moves bit 1 to bit 64, which falls out of the 64-bit
    // bitmap; offset 1 of the new window must still read as unseen.
    DedupWindow shift_out;
    CHECK(shift_out.accept(1000));
    CHECK(shift_out.accept(999));
    CHECK(shift_out.accept(1063));  // diff 63
    CHECK(shift_out.max_seq() == 1063);
    CHECK(!shift_out.accept(1000)); // old max at offset 63, still seen
    CHECK(shift_out.accept(1062));  // offset 1 must be free
    CHECK(!shift_out.accept(1062));
    CHECK(!shift_out.accept(999));  // offset 64, out of window
}

void test_dedup_forward_jump_window_reset() {
    const uint32_t jumps[] = {64u, 65u, 1000u, 0x7FFFFFFFu};
    for (uint32_t jump : jumps) {
        DedupWindow w;
        CHECK(w.accept(1000));
        CHECK(w.accept(999));  // set bit 1 so a stale bitmap can be detected
        const uint32_t next = 1000u + jump;
        CHECK(w.accept(next));
        CHECK(w.max_seq() == next);
        CHECK(!w.accept(next));        // new max recorded
        CHECK(!w.accept(1000));        // old max is outside the new window
        CHECK(!w.accept(999));         // old history is outside
        CHECK(w.accept(next - 1u));    // stale bit 1 must have been cleared
        CHECK(!w.accept(next - 1u));
        CHECK(w.accept(next - 63u));   // farthest in-window unseen slot
        CHECK(!w.accept(next - 63u));
        CHECK(!w.accept(next - 64u));  // first out-of-window slot
        CHECK(w.max_seq() == next);
    }
}

void test_dedup_full_window_and_sliding_expiry() {
    DedupWindow full;
    CHECK(full.accept(1000));
    for (uint32_t offset = 1; offset <= 63; ++offset) {
        CHECK(full.accept(1000u - offset));
    }
    CHECK(full.max_seq() == 1000);

    // All 64 slots are marked; every replay is rejected.
    for (uint32_t offset = 0; offset <= 63; ++offset) {
        CHECK(!full.accept(1000u - offset));
    }
    CHECK(!full.accept(1000u - 64u));
    CHECK(full.max_seq() == 1000);

    // Advancing by one slides the window to [938, 1001]: old seq 937 falls out
    // and every one of the 64 in-window sequences remains known.
    CHECK(full.accept(1001));
    CHECK(full.max_seq() == 1001);
    for (uint32_t seq = 938; seq <= 1001; ++seq) {
        CHECK(!full.accept(seq));
    }
    CHECK(!full.accept(937));

    // Partial fill then shift by 63 exposes unseen holes in the new window.
    DedupWindow partial;
    CHECK(partial.accept(1000));
    CHECK(partial.accept(990));   // offset 10, seen
    CHECK(partial.accept(1063));  // diff 63 -> window [1000, 1063]
    CHECK(partial.max_seq() == 1063);
    CHECK(!partial.accept(1000)); // old max still visible at offset 63
    CHECK(partial.accept(1062));  // offset 1, unseen
    CHECK(!partial.accept(1062));
    CHECK(partial.accept(1001));  // offset 62, unseen
    CHECK(!partial.accept(1001));
    CHECK(!partial.accept(990));  // offset 73, outside
    CHECK(!partial.accept(999));  // offset 64, outside
}

void test_dedup_sequence_wrap() {
    DedupWindow w;
    CHECK(w.accept(0xFFFFFFFFu));
    CHECK(w.accept(0));  // diff +1 across wrap
    CHECK(w.max_seq() == 0);
    CHECK(w.accept(1));
    CHECK(w.max_seq() == 1);
    CHECK(!w.accept(0));           // seen, offset 1
    CHECK(!w.accept(0xFFFFFFFFu)); // seen, offset 2 across wrap
    CHECK(!w.accept(1));
    CHECK(w.accept(0xFFFFFFFEu));  // unseen, offset 3 across wrap
    CHECK(!w.accept(0xFFFFFFFEu));
    CHECK(w.max_seq() == 1);

    // Backward offsets across 0 use modular arithmetic: 1..63 accepted, 64+ rejected.
    for (uint32_t offset = 1; offset <= 63; ++offset) {
        DedupWindow b;
        CHECK(b.accept(0));
        const uint32_t seq = static_cast<uint32_t>(0u - offset);
        CHECK(b.accept(seq));
        CHECK(b.max_seq() == 0);
        CHECK(!b.accept(seq));
    }
    DedupWindow outside;
    CHECK(outside.accept(0));
    CHECK(!outside.accept(0u - 64u));
    CHECK(!outside.accept(0u - 1000u));
    CHECK(outside.accept(0u - 63u));

    // Forward jump of 63 across wrap: old max stays at offset 63, offset 1 is free.
    DedupWindow jump63;
    const uint32_t old_max = 0xFFFFFFF5u;  // UINT32_MAX - 10
    const uint32_t new_max = old_max + 63u; // wraps to 0x34
    CHECK(jump63.accept(old_max));
    CHECK(jump63.accept(new_max));
    CHECK(jump63.max_seq() == new_max);
    CHECK(new_max == 52u);
    CHECK(!jump63.accept(old_max));      // offset 63 across wrap
    CHECK(jump63.accept(new_max - 1u));  // offset 1, unseen
    CHECK(!jump63.accept(new_max - 1u));
    CHECK(!jump63.accept(new_max - 64u)); // one before old max, outside

    // Forward jump of exactly 64 across wrap resets the window.
    DedupWindow jump64;
    const uint32_t old64 = 0xFFFFFFF0u;
    const uint32_t new64 = old64 + 64u;  // wraps to 0x30
    CHECK(jump64.accept(old64));
    CHECK(jump64.accept(new64));
    CHECK(jump64.max_seq() == new64);
    CHECK(new64 == 48u);
    CHECK(!jump64.accept(old64));         // exactly 64 behind -> outside
    CHECK(!jump64.accept(new64 - 64u));
    CHECK(jump64.accept(new64 - 63u));    // farthest in-window slot, unseen
    CHECK(!jump64.accept(new64 - 63u));
}

void test_dedup_half_range_boundary() {
    // With the int32_t modular difference used by accept(), differences in
    // [1, 2^31 - 1] are forward and 2^31 aliases to INT32_MIN (backward branch,
    // whose unsigned distance is 2^31 >= 64, so it is rejected).
    DedupWindow fwd;
    CHECK(fwd.accept(0));
    CHECK(fwd.accept(0x7FFFFFFFu));  // diff = INT32_MAX, huge forward reset
    CHECK(fwd.max_seq() == 0x7FFFFFFFu);

    DedupWindow half;
    CHECK(half.accept(0));
    CHECK(!half.accept(0x80000000u)); // diff = INT32_MIN -> backward, rejected
    CHECK(half.max_seq() == 0);

    DedupWindow past_half;
    CHECK(past_half.accept(0));
    CHECK(!past_half.accept(0x80000001u)); // backward, distance > 64
    CHECK(past_half.max_seq() == 0);

    DedupWindow fwd_from_max;
    CHECK(fwd_from_max.accept(0xFFFFFFFFu));
    CHECK(fwd_from_max.accept(0x7FFFFFFEu)); // diff = +INT32_MAX across wrap
    CHECK(fwd_from_max.max_seq() == 0x7FFFFFFEu);

    DedupWindow half_from_max;
    CHECK(half_from_max.accept(0xFFFFFFFFu));
    CHECK(!half_from_max.accept(0x7FFFFFFFu)); // diff = INT32_MIN
    CHECK(half_from_max.max_seq() == 0xFFFFFFFFu);

    DedupWindow beyond_half_from_max;
    CHECK(beyond_half_from_max.accept(0xFFFFFFFFu));
    CHECK(!beyond_half_from_max.accept(0x80000000u)); // negative modular diff
    CHECK(beyond_half_from_max.max_seq() == 0xFFFFFFFFu);
}

void test_dedup_reference_model() {
    // Independent model of the documented semantics: a 64-entry window
    // [max_seq - 63, max_seq], any forward seq accepted, backward seq accepted
    // once only when within 63 behind max.
    struct Model {
        bool empty = true;
        uint32_t max_seq = 0;
        std::vector<uint32_t> seen;

        bool accept(uint32_t seq) {
            if (empty) {
                empty = false;
                max_seq = seq;
                seen.clear();
                seen.push_back(seq);
                return true;
            }
            const int32_t diff = static_cast<int32_t>(seq - max_seq);
            if (diff > 0) {
                max_seq = seq;
                std::vector<uint32_t> kept;
                kept.reserve(seen.size() + 1);
                for (uint32_t s : seen) {
                    if (max_seq - s < 64) kept.push_back(s);
                }
                kept.push_back(seq);
                seen.swap(kept);
                return true;
            }
            if (max_seq - seq >= 64) return false;
            for (uint32_t s : seen) {
                if (s == seq) return false;
            }
            seen.push_back(seq);
            return true;
        }

        void reset() {
            empty = true;
            max_seq = 0;
            seen.clear();
        }
    };

    DedupWindow w;
    Model model;
    uint32_t rng = 0x12345678u;
    auto next_u32 = [&rng]() {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return rng;
    };

    const uint32_t deltas[] = {0u, 1u, 2u, 62u, 63u, 64u, 65u,
                               0x7FFFFFFEu, 0x7FFFFFFFu,
                               0x80000000u, 0x80000001u, 0xFFFFFFFFu};
    const uint32_t edges[] = {0u, 1u, 2u, 0x7FFFFFFEu, 0x7FFFFFFFu,
                              0x80000000u, 0x80000001u,
                              0xFFFFFFFEu, 0xFFFFFFFFu};

    for (int step = 0; step < 3000; ++step) {
        const uint32_t r = next_u32();
        if ((r & 7u) == 0) {
            w.reset();
            model.reset();
            CHECK(w.max_seq() == 0);
            CHECK(model.max_seq == 0);
            continue;
        }

        const uint32_t d = next_u32();
        const uint32_t kind = (r >> 3) & 3u;
        uint32_t seq = 0;
        if (kind == 0) {
            // Around the window boundary: max +/- 100, including duplicate 0.
            seq = model.max_seq + (d % 201u) - 100u;
        } else if (kind == 1) {
            // Exact modular deltas around 0, 63, 64 and the half-range split.
            seq = model.max_seq + deltas[d % (sizeof(deltas) / sizeof(deltas[0]))];
        } else if (kind == 2) {
            // Absolute edge values of the uint32 range.
            seq = edges[d % (sizeof(edges) / sizeof(edges[0]))];
        } else {
            // Uniform random sequence (mostly huge forward/backward jumps).
            seq = d;
        }

        const bool expected = model.accept(seq);
        CHECK(w.accept(seq) == expected);
        CHECK(w.max_seq() == model.max_seq);
    }
}

// ================================================================ 10. TrafficRouter CTRL RX (P3)

constexpr uint32_t kCtrlTestLocalSession = 0x1234u;

PacketView make_ctrl_view(uint32_t session_id, uint32_t type_seq,
                          const uint8_t* payload, uint16_t payload_length,
                          PacketType type = PacketType::CTRL,
                          uint8_t link_id = 0) {
    PacketView packet{};
    packet.common_header.version = multipath::PROTOCOL_VERSION;
    packet.common_header.type = type;
    packet.common_header.type_seq = type_seq;
    packet.common_header.link_id = link_id;
    packet.common_header.session_id = session_id;
    packet.common_header.payload_length = payload_length;
    packet.payload = payload;
    return packet;
}

void send_ctrl_payload(TrafficRouter& router, uint32_t session_id,
                       uint32_t seq, const std::string& payload,
                       uint8_t link_id = 0) {
    const uint8_t* data = payload.empty()
                              ? nullptr
                              : reinterpret_cast<const uint8_t*>(payload.data());
    const PacketView view = make_ctrl_view(
        session_id, seq, data, static_cast<uint16_t>(payload.size()),
        PacketType::CTRL, link_id);
    router.route_rx(view);
}

// Drive a real LinkManager through PROBE -> PROBE_ACK so peer_session_id(link_id)
// transitions exactly as it does in production (0 -> known -> restarted).
void confirm_peer_session(LinkManager& lm, FakeTransport& transport,
                          uint8_t link_id, uint32_t peer_session_id) {
    sleep_tick(1);
    lm.on_timer();
    send_probe_ack(lm, last_probe_seq(transport), link_id,
                   peer_session_id, kCtrlTestLocalSession);
    CHECK(lm.peer_session_id(link_id) == peer_session_id);
}

struct CtrlEnv {
    LinkManager lm;
    FakeTransport* transport;
    std::vector<std::string> delivered;
    TrafficRouter router;

    explicit CtrlEnv(bool with_deliver = true)
        : lm(kCtrlTestLocalSession, probe_cfg_ms(1, 10000)),
          transport(add_fake_link(lm, 0)),
          delivered(),
          router(lm) {
        if (with_deliver) {
            router.set_data_rx_handler([this](const PacketView& packet) {
                record(packet.payload, packet.common_header.payload_length);
            });
        }
    }

    CtrlEnv(const CtrlEnv&) = delete;
    CtrlEnv& operator=(const CtrlEnv&) = delete;

    void record(const uint8_t* payload, std::size_t len) {
        if (len == 0) {
            delivered.emplace_back();
        } else {
            delivered.emplace_back(reinterpret_cast<const char*>(payload), len);
        }
    }

    void set_peer(uint32_t peer_session_id) {
        confirm_peer_session(lm, *transport, 0, peer_session_id);
    }
};

void test_ctrl_normal_delivery_and_duplicates() {
    CtrlEnv env;
    env.set_peer(100);

    send_ctrl_payload(env.router, 100, 1, "first");
    send_ctrl_payload(env.router, 100, 2, "second");
    const std::vector<std::string> expected = {"first", "second"};
    CHECK(env.delivered == expected);

    // Duplicate copies must not be delivered again, even with different bytes.
    send_ctrl_payload(env.router, 100, 1, "dup-first");
    send_ctrl_payload(env.router, 100, 2, "dup-second");
    CHECK(env.delivered == expected);
}

void test_ctrl_out_of_order_and_old_packet_edges() {
    CtrlEnv ooo;
    ooo.set_peer(100);
    send_ctrl_payload(ooo.router, 100, 10, "ten");
    send_ctrl_payload(ooo.router, 100, 8, "eight");
    const std::vector<std::string> expected_ooo = {"ten", "eight"};
    CHECK(ooo.delivered == expected_ooo);
    send_ctrl_payload(ooo.router, 100, 8, "eight-again");
    send_ctrl_payload(ooo.router, 100, 10, "ten-again");
    CHECK(ooo.delivered == expected_ooo);

    // After seq 100: offset 63 (seq 37) is still in-window, offset 64 (36)
    // and older (35) are outside the window.
    CtrlEnv env;
    env.set_peer(100);
    send_ctrl_payload(env.router, 100, 100, "hundred");
    send_ctrl_payload(env.router, 100, 36, "offset-64");
    CHECK(env.delivered == std::vector<std::string>({"hundred"}));
    send_ctrl_payload(env.router, 100, 37, "offset-63");
    CHECK(env.delivered == std::vector<std::string>({"hundred", "offset-63"}));
    send_ctrl_payload(env.router, 100, 35, "offset-65");
    send_ctrl_payload(env.router, 100, 100, "dup-hundred");
    CHECK(env.delivered == std::vector<std::string>({"hundred", "offset-63"}));
}

void test_ctrl_sequence_wrap() {
    CtrlEnv env;
    env.set_peer(100);

    send_ctrl_payload(env.router, 100, 0xFFFFFFFFu, "ffffffff");
    send_ctrl_payload(env.router, 100, 0u, "zero");
    send_ctrl_payload(env.router, 100, 1u, "one");
    send_ctrl_payload(env.router, 100, 0xFFFFFFFEu, "fffffffe");
    const std::vector<std::string> expected = {
        "ffffffff", "zero", "one", "fffffffe"};
    CHECK(env.delivered == expected);

    // Replays of the wrapped sequences are all rejected.
    send_ctrl_payload(env.router, 100, 0xFFFFFFFFu, "dup");
    send_ctrl_payload(env.router, 100, 0u, "dup");
    send_ctrl_payload(env.router, 100, 1u, "dup");
    send_ctrl_payload(env.router, 100, 0xFFFFFFFEu, "dup");
    CHECK(env.delivered == expected);
}

void test_ctrl_invalid_packets_are_dropped() {
    CtrlEnv env;
    env.set_peer(100);

    const std::string payload = "data";
    const uint8_t* data = reinterpret_cast<const uint8_t*>(payload.data());
    const uint16_t data_len = static_cast<uint16_t>(payload.size());

    // Non-CTRL traffic is not handled by CTRL dispatch; VIDEO/FEC use data RX.
    CHECK(!env.router.route_rx(
        make_ctrl_view(100, 1, data, data_len, PacketType::PROBE)));
    CHECK(!env.router.route_rx(
        make_ctrl_view(100, 1, data, data_len, PacketType::PROBE_ACK)));
    CHECK(!env.router.route_rx(
        make_ctrl_view(100, 1, data, data_len, static_cast<PacketType>(0xFF))));
    CHECK(env.delivered.empty());

    // Session id 0, oversized payload_length, and len > 0 with null payload.
    env.router.route_rx(make_ctrl_view(0, 1, data, data_len));
    env.router.route_rx(make_ctrl_view(
        100, 1, data, static_cast<uint16_t>(multipath::MAX_UDP_PAYLOAD + 1)));
    env.router.route_rx(make_ctrl_view(100, 1, data, static_cast<uint16_t>(0xFFFFu)));
    env.router.route_rx(make_ctrl_view(100, 1, nullptr, data_len));
    CHECK(env.delivered.empty());

    // None of the rejected packets consumed seq 1 (or changed session state).
    send_ctrl_payload(env.router, 100, 1, "ok");
    CHECK(env.delivered == std::vector<std::string>({"ok"}));

    // len == 0 is invalid (CTRL requires 1..MAX_CTRL_PAYLOAD bytes): dropped,
    // and the rejected packet must not consume seq 2.
    send_ctrl_payload(env.router, 100, 2, std::string());
    CHECK(env.delivered.size() == 1);
    send_ctrl_payload(env.router, 100, 2, "after-empty");
    CHECK(env.delivered.size() == 2);
    CHECK(env.delivered[1] == "after-empty");

    // len == MAX_CTRL_PAYLOAD is the inclusive upper boundary; 1188+ is
    // rejected (hook semantics changed from MAX_UDP_PAYLOAD to MAX_CTRL_PAYLOAD).
    const std::string max_payload(
        static_cast<std::size_t>(multipath::MAX_CTRL_PAYLOAD), 'M');
    send_ctrl_payload(env.router, 100, 3, max_payload);
    CHECK(env.delivered.size() == 3);
    CHECK(env.delivered[2] == max_payload);

    send_ctrl_payload(env.router, 100, 4, std::string(
        static_cast<std::size_t>(multipath::MAX_CTRL_PAYLOAD + 1), 'N'));
    CHECK(env.delivered.size() == 3);
}

void test_ctrl_null_deliver_callback_is_dropped() {
    CtrlEnv env(false);
    env.set_peer(100);
    send_ctrl_payload(env.router, 100, 1, "no-callback");
    send_ctrl_payload(env.router, 100, 2, "no-callback");
    CHECK(env.delivered.empty());
}

void test_ctrl_session_unconfirmed() {
    CtrlEnv env;
    CHECK(env.lm.peer_session_id(0) == 0);

    // LinkManager has no confirmed peer yet: packets must not be delivered.
    send_ctrl_payload(env.router, 100, 1, "unconfirmed");
    send_ctrl_payload(env.router, 200, 1, "unconfirmed");
    CHECK(env.delivered.empty());

    // Confirming the link session lets the same seq through on first valid arrival.
    env.set_peer(100);
    send_ctrl_payload(env.router, 100, 1, "confirmed");
    CHECK(env.delivered == std::vector<std::string>({"confirmed"}));

    // With a known link session, a mismatching packet session is still dropped.
    CtrlEnv wrong;
    wrong.set_peer(100);
    send_ctrl_payload(wrong.router, 200, 1, "wrong-sid");
    CHECK(wrong.delivered.empty());
    send_ctrl_payload(wrong.router, 100, 1, "right-sid");
    CHECK(wrong.delivered == std::vector<std::string>({"right-sid"}));
}

void test_ctrl_peer_restart_resets_dedup() {
    CtrlEnv env;
    env.set_peer(100);
    send_ctrl_payload(env.router, 100, 1, "old-session-seq1");
    CHECK(env.delivered == std::vector<std::string>({"old-session-seq1"}));
    send_ctrl_payload(env.router, 100, 1, "old-dup");
    CHECK(env.delivered.size() == 1);

    // Peer restarts with a new session id; seq 1 must be accepted again.
    env.set_peer(200);
    send_ctrl_payload(env.router, 200, 1, "new-session-seq1");
    CHECK(env.delivered ==
          std::vector<std::string>({"old-session-seq1", "new-session-seq1"}));
    send_ctrl_payload(env.router, 200, 1, "new-dup");
    CHECK(env.delivered.size() == 2);
}

void test_ctrl_stale_session_does_not_touch_window() {
    CtrlEnv env;
    env.set_peer(200);
    send_ctrl_payload(env.router, 200, 5, "five");
    CHECK(env.delivered == std::vector<std::string>({"five"}));

    // A packet from the old session must be dropped without resetting the window.
    send_ctrl_payload(env.router, 100, 6, "stale-six");
    CHECK(env.delivered.size() == 1);

    // The window still contains seq 5, so a replay is rejected.
    send_ctrl_payload(env.router, 200, 5, "five-dup");
    CHECK(env.delivered.size() == 1);

    // The stale seq 6 was never consumed by the old-session packet.
    send_ctrl_payload(env.router, 200, 6, "six");
    CHECK(env.delivered == std::vector<std::string>({"five", "six"}));
}

void test_ctrl_duplicate_across_links_same_session() {
    LinkManager lm(kCtrlTestLocalSession, probe_cfg_ms(1, 10000));
    FakeTransport* t0 = add_fake_link(lm, 0);
    FakeTransport* t1 = add_fake_link(lm, 1);
    confirm_peer_session(lm, *t0, 0, 100);
    confirm_peer_session(lm, *t1, 1, 100);

    std::vector<std::string> delivered;
    TrafficRouter router(lm);
    router.set_data_rx_handler([&delivered](const PacketView& packet) {
        delivered.emplace_back(
            reinterpret_cast<const char*>(packet.payload),
            packet.common_header.payload_length);
    });

    // Same (peer session, seq) arriving on two links is delivered once.
    send_ctrl_payload(router, 100, 7, "link0", 0);
    send_ctrl_payload(router, 100, 7, "link1", 1);
    CHECK(delivered == std::vector<std::string>({"link0"}));

    send_ctrl_payload(router, 100, 8, "link1-new", 1);
    CHECK(delivered == std::vector<std::string>({"link0", "link1-new"}));
}

void test_ctrl_lm_handler_routes_to_engine() {
    CtrlEnv env;
    env.set_peer(100);
    const std::string payload = "routed";
    const PacketView ctrl_view = make_ctrl_view(
        100, 1, reinterpret_cast<const uint8_t*>(payload.data()),
        static_cast<uint16_t>(payload.size()));
    CHECK(env.lm.recv_packet(0, ctrl_view));
    CHECK(env.delivered == std::vector<std::string>({"routed"}));

    const PacketView video_view = make_ctrl_view(
        100, 2, reinterpret_cast<const uint8_t*>(payload.data()),
        static_cast<uint16_t>(payload.size()), PacketType::VIDEO);
    CHECK(env.lm.recv_packet(0, video_view));
    CHECK(env.delivered.size() == 2);
    if (env.delivered.size() == 2) CHECK(env.delivered[1] == payload);
}

void test_ctrl_rx_uses_local_link_id() {
    CtrlEnv env;
    env.set_peer(100);

    const std::string payload = "local-link";
    // Sender's header link_id is 1, but the packet arrives on local slot 0.
    const PacketView view = make_ctrl_view(
        100, 1, reinterpret_cast<const uint8_t*>(payload.data()),
        static_cast<uint16_t>(payload.size()), PacketType::CTRL, 1);
    CHECK(env.lm.recv_packet(0, view));
    CHECK(env.delivered == std::vector<std::string>({"local-link"}));
}

// ================================================================ 11. TrafficRouter control TX (P3)

ProbeConfig degraded_probe_cfg() {
    ProbeConfig cfg = probe_cfg_ms(1, 10000);
    cfg.recover_on_rtt_ms = 20.0;
    cfg.degrade_on_rtt_ms = 40.0;
    return cfg;
}

struct SendCtrlEnv {
    LinkManager lm;
    std::array<FakeTransport*, multipath::MAX_LINKS> links{};
    TrafficRouter router;

    explicit SendCtrlEnv(uint32_t session_id = kCtrlTestLocalSession,
                         ProbeConfig cfg = probe_cfg_ms(1, 10000),
                         TrafficRouter::DataRxFn on_deliver = nullptr)
        : lm(session_id, cfg), links{}, router(lm) {
        if (on_deliver) router.set_data_rx_handler(std::move(on_deliver));
    }

    SendCtrlEnv(const SendCtrlEnv&) = delete;
    SendCtrlEnv& operator=(const SendCtrlEnv&) = delete;

    void add_link(uint8_t link_id) {
        CHECK(link_id < links.size());
        CHECK(links[link_id] == nullptr);
        auto t = std::make_unique<FakeTransport>();
        links[link_id] = t.get();
        CHECK(lm.add_link(link_id, std::move(t)));
    }

    FakeTransport& link(uint8_t link_id) {
        CHECK(link_id < links.size() && links[link_id] != nullptr);
        return *links[link_id];
    }

    void confirm_link(uint8_t link_id, uint32_t peer_session_id,
                      bool degraded = false) {
        sleep_tick(1);
        lm.on_timer();
        if (degraded) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        send_probe_ack(lm, last_probe_seq(link(link_id)), link_id,
                       peer_session_id, lm.session_id());
        LinkState state = LinkState::Down;
        CHECK(lm.get_link_state(link_id, state));
        CHECK(state == (degraded ? LinkState::Degraded : LinkState::Active));
    }

    void clear_sent() {
        for (FakeTransport* t : links) {
            if (t != nullptr) t->sent.clear();
        }
    }
};

bool expect_ctrl_packet(const std::vector<uint8_t>& bytes, uint8_t link_id,
                        uint32_t session_id, const std::string& payload,
                        PacketView& out_view) {
    CHECK(!bytes.empty());
    const bool decoded =
        !bytes.empty() &&
        multipath::packet_decode(bytes.data(), bytes.size(), out_view);
    CHECK(decoded);
    if (!decoded) return false;
    CHECK(out_view.common_header.version == multipath::PROTOCOL_VERSION);
    CHECK(out_view.common_header.type == PacketType::CTRL);
    CHECK(out_view.common_header.link_id == link_id);
    CHECK(out_view.common_header.session_id == session_id);
    CHECK(out_view.common_header.payload_length ==
          static_cast<uint16_t>(payload.size()));
    CHECK(payload.empty() ||
          std::memcmp(out_view.payload, payload.data(), payload.size()) == 0);
    return true;
}

uint32_t ctrl_seq_of(const std::vector<uint8_t>& bytes) {
    PacketView view{};
    const bool decoded =
        multipath::packet_decode(bytes.data(), bytes.size(), view);
    CHECK(decoded);
    if (!decoded) return 0;
    CHECK(view.common_header.type == PacketType::CTRL);
    return view.common_header.type_seq;
}

void test_ctrl_send_dual_active() {
    SendCtrlEnv env;
    env.add_link(0);
    env.add_link(1);
    env.confirm_link(0, 100u);
    env.confirm_link(1, 100u);
    env.clear_sent();

    const std::string payload = "dual-active-payload";
    CHECK(env.router.send_ctrl(
        reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
    CHECK(env.link(0).sent.size() == 1);
    CHECK(env.link(1).sent.size() == 1);
    if (env.link(0).sent.size() == 1 && env.link(1).sent.size() == 1) {
        PacketView v0{}, v1{};
        expect_ctrl_packet(env.link(0).sent[0], 0, env.lm.session_id(),
                           payload, v0);
        expect_ctrl_packet(env.link(1).sent[0], 1, env.lm.session_id(),
                           payload, v1);
        CHECK(v0.common_header.type_seq == v1.common_header.type_seq);
    }
}

void test_ctrl_send_active_and_degraded() {
    SendCtrlEnv env(kCtrlTestLocalSession, degraded_probe_cfg());
    env.add_link(0);
    env.add_link(1);
    env.confirm_link(0, 100u, false);
    env.confirm_link(1, 100u, true);
    env.clear_sent();

    const std::string payload = "active-and-degraded";
    CHECK(env.router.send_ctrl(
        reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
    CHECK(env.link(0).sent.size() == 1);
    CHECK(env.link(1).sent.size() == 1);
    if (env.link(0).sent.size() == 1 && env.link(1).sent.size() == 1) {
        PacketView v0{}, v1{};
        expect_ctrl_packet(env.link(0).sent[0], 0, env.lm.session_id(),
                           payload, v0);
        expect_ctrl_packet(env.link(1).sent[0], 1, env.lm.session_id(),
                           payload, v1);
        CHECK(v0.common_header.type_seq == v1.common_header.type_seq);
    }
}

void test_ctrl_send_sequence_monotonic() {
    SendCtrlEnv env;
    env.add_link(0);
    env.add_link(1);
    env.confirm_link(0, 100u);
    env.confirm_link(1, 100u);
    env.clear_sent();

    for (int i = 0; i < 3; ++i) {
        const std::string payload = "seq-" + std::to_string(i);
        CHECK(env.router.send_ctrl(
            reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
    }
    CHECK(env.link(0).sent.size() == 3);
    CHECK(env.link(1).sent.size() == 3);
    if (env.link(0).sent.size() == 3 && env.link(1).sent.size() == 3) {
        uint32_t prev = ctrl_seq_of(env.link(0).sent[0]);
        CHECK(ctrl_seq_of(env.link(1).sent[0]) == prev);
        for (std::size_t i = 1; i < 3; ++i) {
            const uint32_t seq0 = ctrl_seq_of(env.link(0).sent[i]);
            const uint32_t seq1 = ctrl_seq_of(env.link(1).sent[i]);
            CHECK(seq0 == prev + 1u);
            CHECK(seq1 == seq0);
            prev = seq0;
        }
    }
}

void test_ctrl_send_state_filtering() {
    const std::string payload = "state-filter";
    const uint8_t* data = reinterpret_cast<const uint8_t*>(payload.data());

    // Active + Down: only the Active link receives the packet.
    SendCtrlEnv active_down;
    active_down.add_link(0);
    active_down.add_link(1);
    active_down.confirm_link(0, 100u);
    LinkState state = LinkState::Active;
    CHECK(active_down.lm.get_link_state(0, state));
    CHECK(state == LinkState::Active);
    CHECK(active_down.lm.get_link_state(1, state));
    CHECK(state == LinkState::Down);
    active_down.clear_sent();
    CHECK(active_down.router.send_ctrl(data, payload.size()));
    CHECK(active_down.link(0).sent.size() == 1);
    CHECK(active_down.link(1).sent.empty());
    if (active_down.link(0).sent.size() == 1) {
        PacketView view{};
        expect_ctrl_packet(active_down.link(0).sent[0], 0,
                           active_down.lm.session_id(), payload, view);
    }

    // Degraded + Down: Degraded is still usable.
    SendCtrlEnv degraded_down(kCtrlTestLocalSession, degraded_probe_cfg());
    degraded_down.add_link(0);
    degraded_down.add_link(1);
    degraded_down.confirm_link(0, 100u, true);
    CHECK(degraded_down.lm.get_link_state(0, state));
    CHECK(state == LinkState::Degraded);
    CHECK(degraded_down.lm.get_link_state(1, state));
    CHECK(state == LinkState::Down);
    degraded_down.clear_sent();
    CHECK(degraded_down.router.send_ctrl(data, payload.size()));
    CHECK(degraded_down.link(0).sent.size() == 1);
    CHECK(degraded_down.link(1).sent.empty());
    if (degraded_down.link(0).sent.size() == 1) {
        PacketView view{};
        expect_ctrl_packet(degraded_down.link(0).sent[0], 0,
                           degraded_down.lm.session_id(), payload, view);
    }

    // All links Down: no packets, returns false, and does not consume a seq.
    SendCtrlEnv all_down;
    all_down.add_link(0);
    all_down.add_link(1);
    all_down.clear_sent();
    CHECK(!all_down.router.send_ctrl(data, payload.size()));
    CHECK(all_down.link(0).sent.empty());
    CHECK(all_down.link(1).sent.empty());

    // After a link becomes usable, the first successful send still uses seq 0.
    all_down.confirm_link(0, 100u);
    all_down.clear_sent();
    CHECK(all_down.router.send_ctrl(data, payload.size()));
    CHECK(all_down.link(0).sent.size() == 1);
    CHECK(all_down.link(1).sent.empty());
    if (all_down.link(0).sent.size() == 1) {
        CHECK(ctrl_seq_of(all_down.link(0).sent[0]) == 0u);
    }

    // No registered links at all: no packets, returns false.
    SendCtrlEnv empty;
    CHECK(!empty.router.send_ctrl(data, payload.size()));
}

void test_ctrl_send_transport_failure() {
    SendCtrlEnv env;
    env.add_link(0);
    env.add_link(1);
    env.confirm_link(0, 100u);
    env.confirm_link(1, 100u);
    env.clear_sent();

    const std::string payload = "fallback-to-link1";
    const uint8_t* data = reinterpret_cast<const uint8_t*>(payload.data());

    // Link 0 send fails; link 1 must still be attempted and receive the packet.
    env.link(0).send_ok = false;
    CHECK(env.router.send_ctrl(data, payload.size()));
    CHECK(env.link(0).sent.empty());
    CHECK(env.link(1).sent.size() == 1);
    if (env.link(1).sent.size() == 1) {
        PacketView view{};
        expect_ctrl_packet(env.link(1).sent[0], 1, env.lm.session_id(),
                           payload, view);
    }

    // All sends fail: returns false, no packets, sequence not consumed.
    env.link(1).send_ok = false;
    env.clear_sent();
    CHECK(!env.router.send_ctrl(data, payload.size()));
    CHECK(env.link(0).sent.empty());
    CHECK(env.link(1).sent.empty());

    // Re-enabling link 1: next successful send uses seq 1 (not 2).
    env.link(1).send_ok = true;
    env.clear_sent();
    CHECK(env.router.send_ctrl(data, payload.size()));
    CHECK(env.link(0).sent.empty());
    CHECK(env.link(1).sent.size() == 1);
    if (env.link(1).sent.size() == 1) {
        CHECK(ctrl_seq_of(env.link(1).sent[0]) == 1u);
    }
}

void test_ctrl_send_parameter_validation() {
    SendCtrlEnv env;
    env.add_link(0);
    env.add_link(1);
    env.confirm_link(0, 100u);
    env.confirm_link(1, 100u);
    env.clear_sent();

    const uint8_t byte = 0x42;

    // Null payload with len > 0: rejected, no packets, sequence not advanced.
    CHECK(!env.router.send_ctrl(nullptr, 1));
    CHECK(env.link(0).sent.empty());
    CHECK(env.link(1).sent.empty());

    // Oversized payloads: rejected, no packets, sequence not advanced.
    CHECK(!env.router.send_ctrl(&byte, multipath::MAX_CTRL_PAYLOAD + 1));
    CHECK(env.link(0).sent.empty());
    CHECK(env.link(1).sent.empty());
    CHECK(!env.router.send_ctrl(&byte, 65535));
    CHECK(env.link(0).sent.empty());
    CHECK(env.link(1).sent.empty());

    // The first valid send must still use sequence 0.
    const std::string first = "first-after-invalid";
    CHECK(env.router.send_ctrl(
        reinterpret_cast<const uint8_t*>(first.data()), first.size()));
    CHECK(env.link(0).sent.size() == 1);
    CHECK(env.link(1).sent.size() == 1);
    if (env.link(0).sent.size() == 1) {
        CHECK(ctrl_seq_of(env.link(0).sent[0]) == 0u);
        PacketView view{};
        expect_ctrl_packet(env.link(0).sent[0], 0, env.lm.session_id(),
                           first, view);
    }

    // Invalid call between valid calls must not consume a sequence number.
    CHECK(!env.router.send_ctrl(&byte, multipath::MAX_CTRL_PAYLOAD + 1));
    const std::string second = "second-after-invalid";
    CHECK(env.router.send_ctrl(
        reinterpret_cast<const uint8_t*>(second.data()), second.size()));
    CHECK(env.link(0).sent.size() == 2);
    if (env.link(0).sent.size() == 2) {
        CHECK(ctrl_seq_of(env.link(0).sent[1]) == 1u);
    }

    // Maximum legal CTRL payload encodes, sends and decodes exactly.
    const std::string max_payload(
        static_cast<std::size_t>(multipath::MAX_CTRL_PAYLOAD), '\x5A');
    CHECK(env.router.send_ctrl(
        reinterpret_cast<const uint8_t*>(max_payload.data()), max_payload.size()));
    CHECK(env.link(0).sent.size() == 3);
    CHECK(env.link(1).sent.size() == 3);
    if (env.link(0).sent.size() == 3 && env.link(1).sent.size() == 3) {
        PacketView v0{}, v1{};
        expect_ctrl_packet(env.link(0).sent[2], 0, env.lm.session_id(),
                           max_payload, v0);
        expect_ctrl_packet(env.link(1).sent[2], 1, env.lm.session_id(),
                           max_payload, v1);
        CHECK(v0.common_header.payload_length == multipath::MAX_CTRL_PAYLOAD);
    }
}

void test_ctrl_send_zero_length_payload_rejected() {
    SendCtrlEnv env;
    env.add_link(0);
    env.add_link(1);
    env.confirm_link(0, 100u);
    env.confirm_link(1, 100u);
    env.clear_sent();

    // len == 0 is invalid: rejected before sending and before ctrl_seq_ advance.
    CHECK(!env.router.send_ctrl(nullptr, 0));
    const uint8_t dummy = 0;
    CHECK(!env.router.send_ctrl(&dummy, 0));
    CHECK(env.link(0).sent.empty());
    CHECK(env.link(1).sent.empty());

    // First valid send still uses type_seq 0.
    const std::string payload = "after-zero-length";
    CHECK(env.router.send_ctrl(
        reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
    CHECK(env.link(0).sent.size() == 1);
    CHECK(env.link(1).sent.size() == 1);
    if (env.link(0).sent.size() == 1 && env.link(1).sent.size() == 1) {
        CHECK(ctrl_seq_of(env.link(0).sent[0]) == 0u);
        PacketView v0{}, v1{};
        expect_ctrl_packet(env.link(0).sent[0], 0, env.lm.session_id(),
                           payload, v0);
        expect_ctrl_packet(env.link(1).sent[0], 1, env.lm.session_id(),
                           payload, v1);
        CHECK(v0.common_header.type_seq == v1.common_header.type_seq);
    }
}

void test_ctrl_send_end_to_end_dedup() {
    std::vector<std::string> delivered;
    const TrafficRouter::DataRxFn on_deliver =
        [&delivered](const PacketView& packet) {
            delivered.emplace_back(
                reinterpret_cast<const char*>(packet.payload),
                packet.common_header.payload_length);
        };

    SendCtrlEnv node_a(0xAAAAu);
    SendCtrlEnv node_b(0xBBBBu, probe_cfg_ms(1, 10000), on_deliver);
    node_a.add_link(0);
    node_a.add_link(1);
    node_b.add_link(0);
    node_b.add_link(1);
    node_a.confirm_link(0, 0xBBBBu);
    node_a.confirm_link(1, 0xBBBBu);
    node_b.confirm_link(0, 0xAAAAu);
    node_b.confirm_link(1, 0xAAAAu);
    node_a.clear_sent();
    node_b.clear_sent();

    const std::string payload = "e2e-control-payload";
    CHECK(node_a.router.send_ctrl(
        reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
    CHECK(node_a.link(0).sent.size() == 1);
    CHECK(node_a.link(1).sent.size() == 1);
    if (node_a.link(0).sent.size() == 1 && node_a.link(1).sent.size() == 1) {
        PacketView v0{}, v1{};
        const bool ok0 = multipath::packet_decode(
            node_a.link(0).sent[0].data(), node_a.link(0).sent[0].size(), v0);
        const bool ok1 = multipath::packet_decode(
            node_a.link(1).sent[0].data(), node_a.link(1).sent[0].size(), v1);
        CHECK(ok0);
        CHECK(ok1);
        if (ok0 && ok1) {
            node_b.router.route_rx(v0);
            node_b.router.route_rx(v1);
            CHECK(delivered.size() == 1);
            if (!delivered.empty()) CHECK(delivered[0] == payload);
        }
    }
}

// ================================================================ 12. TrafficRouter (P4 glue)

struct RouterEnv {
    LinkManager lm;
    std::array<FakeTransport*, multipath::MAX_LINKS> links{};
    FEC fec;
    TrafficRouter router;

    explicit RouterEnv(TrafficRouter::DataRxFn on_deliver = nullptr,
                       uint8_t fec_group = 4,
                       ProbeConfig cfg = probe_cfg_ms(1, 10000))
        : lm(kCtrlTestLocalSession, cfg),
          links{},
          fec(fec_group),
          router(lm) {
        if (on_deliver) router.set_data_rx_handler(std::move(on_deliver));
    }

    RouterEnv(const RouterEnv&) = delete;
    RouterEnv& operator=(const RouterEnv&) = delete;

    void add_link(uint8_t link_id, uint8_t caps = multipath::kCapAll) {
        CHECK(link_id < links.size());
        CHECK(links[link_id] == nullptr);
        auto transport = std::make_unique<FakeTransport>();
        links[link_id] = transport.get();
        CHECK(lm.add_link(link_id, std::move(transport), caps));
    }

    FakeTransport& link(uint8_t link_id) {
        CHECK(link_id < links.size() && links[link_id] != nullptr);
        return *links[link_id];
    }

    void confirm_link(uint8_t link_id, uint32_t peer_session_id,
                      bool degraded = false) {
        sleep_tick(1);
        lm.on_timer();
        if (degraded) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        send_probe_ack(lm, last_probe_seq(link(link_id)), link_id,
                       peer_session_id, lm.session_id());
        LinkState state = LinkState::Down;
        CHECK(lm.get_link_state(link_id, state));
        CHECK(state == (degraded ? LinkState::Degraded : LinkState::Active));
    }

    void clear_sent() {
        for (FakeTransport* t : links) {
            if (t != nullptr) t->sent.clear();
        }
    }
};

void make_encoded_ctrl(uint8_t* buf, std::size_t cap, uint8_t link_id,
                       uint32_t session_id, uint32_t seq,
                       const std::string& payload, std::size_t& out_len) {
    PacketSend send{};
    send.common_header.version = multipath::PROTOCOL_VERSION;
    send.common_header.type = PacketType::CTRL;
    send.common_header.type_seq = seq;
    send.common_header.link_id = link_id;
    send.common_header.session_id = session_id;
    send.common_header.payload_length = static_cast<uint16_t>(payload.size());
    send.data = reinterpret_cast<const uint8_t*>(payload.data());
    send.data_size = payload.size();
    CHECK(multipath::packet_encode(send, buf, cap));
    out_len = multipath::COMMON_HEADER_SIZE + payload.size();
}

void test_traffic_router_ctrl_rx_dispatch() {
    std::vector<std::string> delivered;
    uint32_t video_count = 0;
    uint32_t fec_count = 0;
    PacketType last_type = PacketType::PROBE;
    uint8_t last_link = 0xFF;
    uint16_t last_payload_len = 0;

    RouterEnv env([&](const PacketView& p) {
        if (p.common_header.type == PacketType::VIDEO) ++video_count;
        if (p.common_header.type == PacketType::FEC) ++fec_count;
        last_type = p.common_header.type;
        last_link = p.common_header.link_id;
        last_payload_len = p.common_header.payload_length;
        delivered.emplace_back(
            p.payload == nullptr ? "" : reinterpret_cast<const char*>(p.payload),
            p.common_header.payload_length);
    });
    env.add_link(0);
    env.confirm_link(0, 100u);

    const std::string payload = "ctrl-rx";
    uint8_t buf[multipath::MAX_UDP_PAYLOAD] = {};
    std::size_t len = 0;
    make_encoded_ctrl(buf, sizeof(buf), 0, 100u, 1, payload, len);
    PacketView view{};
    CHECK(multipath::packet_decode(buf, len, view));
    CHECK(env.lm.recv_packet(0, view));
    CHECK(delivered.size() == 1);
    if (!delivered.empty()) CHECK(delivered[0] == payload);
    CHECK(video_count == 0 && fec_count == 0);
    CHECK(last_type == PacketType::CTRL);
    CHECK(last_link == 0);
    CHECK(last_payload_len == payload.size());

    const uint8_t data[] = {0x5A};
    PacketView video{};
    video.common_header.type = PacketType::VIDEO;
    video.common_header.link_id = 0;
    video.common_header.payload_length = 1;
    video.payload = data;
    CHECK(env.router.route_rx(video));
    CHECK(delivered.size() == 2);
    if (delivered.size() >= 2) CHECK(delivered[1] == std::string(1, '\x5A'));
    CHECK(video_count == 1 && fec_count == 0);
    CHECK(last_type == PacketType::VIDEO);
    CHECK(last_link == 0);
    CHECK(last_payload_len == 1);

    PacketView fec{};
    fec.common_header.type = PacketType::FEC;
    fec.common_header.link_id = 0;
    fec.common_header.payload_length = 1;
    fec.payload = data;
    CHECK(env.router.route_rx(fec));
    CHECK(delivered.size() == 3);
    CHECK(video_count == 1 && fec_count == 1);
    CHECK(last_type == PacketType::FEC);
    CHECK(last_link == 0);
    CHECK(last_payload_len == 1);

    PacketView probe{};
    probe.common_header.type = PacketType::PROBE;
    CHECK(!env.router.route_rx(probe));

    PacketView unknown{};
    unknown.common_header.type = static_cast<PacketType>(0xFF);
    CHECK(!env.router.route_rx(unknown));
    CHECK(delivered.size() == 3);
    CHECK(video_count == 1 && fec_count == 1);

    // Clearing the handler makes VIDEO/FEC safe no-ops.
    env.router.set_data_rx_handler(nullptr);
    CHECK(env.router.route_rx(video));
    CHECK(delivered.size() == 3);
    CHECK(video_count == 1 && fec_count == 1);
}

void test_traffic_router_fec_avoids_last_video_link() {
    RouterEnv env;
    env.add_link(0);
    env.add_link(1);
    env.confirm_link(0, 100u);
    env.confirm_link(1, 100u);
    env.clear_sent();

    const uint8_t payload[4] = {1, 2, 3, 4};
    const uint32_t seqs[4] = {100u, 101u, 102u, 103u};
    FEC::FEC_Pkt fec_pkt{};
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK(env.router.route_video_tx(payload, sizeof(payload), seqs[i]));
        const bool fec_ready = env.fec.add_packet(
            payload, sizeof(payload), static_cast<uint64_t>(i) * 1'000'000ULL,
            seqs[i], fec_pkt);
        CHECK(fec_ready == (i == 3));
    }
    CHECK(env.link(0).sent.size() == 2);
    CHECK(env.link(1).sent.size() == 2);

    CHECK(env.router.route_fec_tx(fec_pkt));
    CHECK(env.link(0).sent.size() == 3);
    CHECK(env.link(1).sent.size() == 2);

    std::array<uint8_t, 4> video_links{};
    video_links.fill(0xFF);
    uint32_t video_count = 0;
    uint32_t fec_count = 0;
    uint8_t fec_link = 0xFF;
    const auto scan = [&](FakeTransport& t) {
        for (const auto& bytes : t.sent) {
            PacketView v{};
            CHECK(multipath::packet_decode(bytes.data(), bytes.size(), v));
            if (v.common_header.type == PacketType::VIDEO) {
                ++video_count;
                bool matched = false;
                for (std::size_t j = 0; j < 4; ++j) {
                    if (v.common_header.type_seq == seqs[j]) {
                        video_links[j] = v.common_header.link_id;
                        matched = true;
                    }
                }
                CHECK(matched);
                CHECK(v.common_header.payload_length == sizeof(payload));
                CHECK(v.payload != nullptr &&
                      std::memcmp(v.payload, payload, sizeof(payload)) == 0);
            } else if (v.common_header.type == PacketType::FEC) {
                ++fec_count;
                fec_link = v.common_header.link_id;
                CHECK(v.fec_header.has_value());
                if (v.fec_header.has_value()) {
                    CHECK(v.fec_header->base_seq == 100u);
                    CHECK(v.fec_header->packet_count == 4);
                }
            }
        }
    };
    scan(env.link(0));
    scan(env.link(1));

    CHECK(video_count == 4);
    CHECK(fec_count == 1);
    CHECK(video_links[0] == 0);
    CHECK(video_links[1] == 1);
    CHECK(video_links[2] == 0);
    CHECK(video_links[3] == 1);
    CHECK(fec_link != video_links[3]);
    CHECK(fec_link == 0);
}

void test_traffic_router_single_link_fec_fallback() {
    RouterEnv env;
    env.add_link(0);
    env.confirm_link(0, 100u);
    env.clear_sent();

    const uint8_t payload[2] = {7, 8};
    const uint32_t seqs[4] = {1u, 2u, 3u, 4u};
    FEC::FEC_Pkt fec_pkt{};
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK(env.router.route_video_tx(payload, sizeof(payload), seqs[i]));
        const bool fec_ready = env.fec.add_packet(
            payload, sizeof(payload), static_cast<uint64_t>(i) * 1'000'000ULL,
            seqs[i], fec_pkt);
        CHECK(fec_ready == (i == 3));
    }
    CHECK(env.link(0).sent.size() == 4);
    CHECK(env.router.route_fec_tx(fec_pkt));
    CHECK(env.link(0).sent.size() == 5);

    uint32_t video_count = 0;
    uint32_t fec_count = 0;
    for (const auto& bytes : env.link(0).sent) {
        PacketView v{};
        CHECK(multipath::packet_decode(bytes.data(), bytes.size(), v));
        CHECK(v.common_header.link_id == 0);
        if (v.common_header.type == PacketType::VIDEO) ++video_count;
        if (v.common_header.type == PacketType::FEC) {
            ++fec_count;
            CHECK(v.fec_header.has_value());
            if (v.fec_header.has_value()) {
                CHECK(v.fec_header->base_seq == 1u);
                CHECK(v.fec_header->packet_count == 4);
            }
        }
    }
    CHECK(video_count == 4);
    CHECK(fec_count == 1);
}

void test_traffic_router_empty_links() {
    RouterEnv env;
    env.add_link(0);
    env.clear_sent();

    const std::string payload = "ctrl-no-link";
    uint8_t buf[multipath::MAX_UDP_PAYLOAD] = {};
    std::size_t len = 0;
    make_encoded_ctrl(buf, sizeof(buf), 0, 100u, 1, payload, len);
    CHECK(!env.router.route_ctrl_tx(buf, static_cast<uint16_t>(len)));

    const uint8_t video_data[1] = {0xAA};
    CHECK(!env.router.route_video_tx(video_data, sizeof(video_data), 0));

    FEC::FEC_Pkt fec_pkt{};
    fec_pkt.group_id = 1;
    fec_pkt.packet_count = 4;
    fec_pkt.parity_len = 4;
    CHECK(!env.router.route_fec_tx(fec_pkt));
    CHECK(env.link(0).sent.empty());
}

void test_traffic_router_reset_state() {
    RouterEnv env;
    env.add_link(0);
    env.add_link(1);
    env.confirm_link(0, 100u);
    env.confirm_link(1, 100u);
    env.clear_sent();

    const uint8_t payload[3] = {1, 2, 3};
    CHECK(env.router.route_video_tx(payload, sizeof(payload), 7u));
    CHECK(env.link(0).sent.size() == 1);
    CHECK(env.link(1).sent.size() == 0);

    // One video leaves cursor=1 and last_video_link_=0.
    env.router.reset();
    env.clear_sent();

    // After reset both cursor and last_video_link_ are back to initial state,
    // so FEC starts from link 0 instead of skipping 0 or starting at link 1.
    FEC::FEC_Pkt fec_pkt{};
    fec_pkt.group_id = 1;
    fec_pkt.base_seq = 0;
    fec_pkt.packet_count = 4;
    fec_pkt.parity_len = 3;
    CHECK(env.router.route_fec_tx(fec_pkt));
    CHECK(env.link(0).sent.size() == 1);
    CHECK(env.link(1).sent.size() == 0);
    {
        PacketView v{};
        CHECK(multipath::packet_decode(env.link(0).sent[0].data(),
                                       env.link(0).sent[0].size(), v));
        CHECK(v.common_header.type == PacketType::FEC);
        CHECK(v.common_header.link_id == 0);
    }
}

void test_link_selection_cap_filters_and_layers() {
    RouterEnv env(nullptr, 4, degraded_probe_cfg());
    env.add_link(0, multipath::kCapCtrl);
    env.add_link(1, multipath::kCapVideo);
    env.add_link(2, static_cast<uint8_t>(multipath::kCapCtrl |
                                        multipath::kCapVideo |
                                        multipath::kCapFec));
    env.add_link(3, static_cast<uint8_t>(multipath::kCapCtrl |
                                        multipath::kCapFec));
    env.confirm_link(0, 100u);
    env.confirm_link(2, 100u, true);
    env.confirm_link(3, 100u);

    const SelectedLinks ctrl = select_links(env.lm, multipath::kCapCtrl);
    CHECK(ctrl.count == 3);
    CHECK(ctrl.links[0] == 0 && ctrl.links[1] == 2 && ctrl.links[2] == 3);

    const SelectedLinks video = select_links(env.lm, multipath::kCapVideo);
    CHECK(video.count == 1 && video.links[0] == 2);

    const SelectedLinks fec = select_links(env.lm, multipath::kCapFec);
    CHECK(fec.count == 2 && fec.links[0] == 2 && fec.links[1] == 3);

    const SelectedLinks all = select_links(env.lm, multipath::kCapAll);
    CHECK(all.count == 3);
    CHECK(select_links(env.lm, multipath::kCapNone).count == 0);

    const SelectedLinks legacy = select_non_down_links(env.lm);
    CHECK(legacy.count == 3);
    CHECK(legacy.links[0] == 0 && legacy.links[1] == 2 && legacy.links[2] == 3);

    const LinkPools ctrl_pools = select_links_by_state(env.lm, multipath::kCapCtrl);
    CHECK(ctrl_pools.active.count == 2);
    CHECK(ctrl_pools.active.links[0] == 0 && ctrl_pools.active.links[1] == 3);
    CHECK(ctrl_pools.degraded.count == 1 && ctrl_pools.degraded.links[0] == 2);

    const LinkPools video_pools = select_links_by_state(env.lm, multipath::kCapVideo);
    CHECK(video_pools.active.count == 0);
    CHECK(video_pools.degraded.count == 1 && video_pools.degraded.links[0] == 2);

    const LinkPools fec_pools = select_links_by_state(env.lm, multipath::kCapFec);
    CHECK(fec_pools.active.count == 1 && fec_pools.active.links[0] == 3);
    CHECK(fec_pools.degraded.count == 1 && fec_pools.degraded.links[0] == 2);
}

void test_traffic_router_ctrl_video_cap_filter_priority() {
    RouterEnv env(nullptr, 4, degraded_probe_cfg());
    env.add_link(0, multipath::kCapCtrl);
    env.add_link(1, multipath::kCapVideo);
    env.add_link(2, multipath::kCapVideo);
    env.confirm_link(0, 100u);
    env.confirm_link(1, 100u);
    env.confirm_link(2, 100u, true);
    env.clear_sent();

    const std::string ctrl_payload = "cap-ctrl";
    uint8_t ctrl_buf[multipath::MAX_UDP_PAYLOAD] = {};
    std::size_t ctrl_len = 0;
    make_encoded_ctrl(ctrl_buf, sizeof(ctrl_buf), 0, 100u, 1,
                      ctrl_payload, ctrl_len);
    CHECK(env.router.route_ctrl_tx(ctrl_buf,
                                   static_cast<uint16_t>(ctrl_len)));
    CHECK(env.link(0).sent.size() == 1);
    CHECK(env.link(1).sent.empty());
    CHECK(env.link(2).sent.empty());

    env.clear_sent();
    const uint8_t video_payload[2] = {1, 2};
    CHECK(env.router.route_video_tx(video_payload, sizeof(video_payload), 11u));
    CHECK(env.router.route_video_tx(video_payload, sizeof(video_payload), 12u));
    CHECK(env.link(0).sent.empty());
    CHECK(env.link(1).sent.size() == 2);
    CHECK(env.link(2).sent.empty());
    if (env.link(1).sent.size() == 2) {
        for (std::size_t i = 0; i < 2; ++i) {
            PacketView v{};
            CHECK(multipath::packet_decode(env.link(1).sent[i].data(),
                                           env.link(1).sent[i].size(), v));
            CHECK(v.common_header.type == PacketType::VIDEO);
            CHECK(v.common_header.link_id == 1);
            CHECK(v.common_header.type_seq == 11u + static_cast<uint32_t>(i));
        }
    }
}

void test_traffic_router_video_degraded_fallback() {
    RouterEnv env(nullptr, 4, degraded_probe_cfg());
    env.add_link(0, multipath::kCapCtrl);
    env.add_link(1, multipath::kCapVideo);
    env.add_link(2, multipath::kCapVideo);
    env.confirm_link(0, 100u);
    env.confirm_link(1, 100u, true);
    env.confirm_link(2, 100u, true);
    env.clear_sent();

    const uint8_t payload[2] = {3, 4};
    CHECK(env.router.route_video_tx(payload, sizeof(payload), 21u));
    CHECK(env.router.route_video_tx(payload, sizeof(payload), 22u));
    CHECK(env.link(0).sent.empty());
    CHECK(env.link(1).sent.size() == 1);
    CHECK(env.link(2).sent.size() == 1);
    if (env.link(1).sent.size() == 1) {
        PacketView v{};
        CHECK(multipath::packet_decode(env.link(1).sent[0].data(),
                                       env.link(1).sent[0].size(), v));
        CHECK(v.common_header.type == PacketType::VIDEO);
        CHECK(v.common_header.link_id == 1);
        CHECK(v.common_header.type_seq == 21u);
    }
    if (env.link(2).sent.size() == 1) {
        PacketView v{};
        CHECK(multipath::packet_decode(env.link(2).sent[0].data(),
                                       env.link(2).sent[0].size(), v));
        CHECK(v.common_header.type == PacketType::VIDEO);
        CHECK(v.common_header.link_id == 2);
        CHECK(v.common_header.type_seq == 22u);
    }
}

void test_traffic_router_fec_caps_priority_and_validation() {
    FEC::FEC_Pkt valid{};
    valid.group_id = 1;
    valid.base_seq = 0;
    valid.packet_count = 4;
    valid.parity_len = 4;
    valid.xor_len = 0;

    // Boundary validation and FEC capability hard filter.
    {
        RouterEnv env;
        env.add_link(0, multipath::kCapFec);
        env.add_link(1, multipath::kCapCtrl);
        env.confirm_link(0, 100u);
        env.confirm_link(1, 100u);
        env.clear_sent();

        FEC::FEC_Pkt bad_count = valid;
        bad_count.packet_count = 0;
        CHECK(!env.router.route_fec_tx(bad_count));

        FEC::FEC_Pkt bad_parity = valid;
        bad_parity.parity_len =
            static_cast<uint16_t>(multipath::MAX_VIDEO_PAYLOAD + 1);
        CHECK(!env.router.route_fec_tx(bad_parity));
        CHECK(env.link(0).sent.empty());
        CHECK(env.link(1).sent.empty());

        CHECK(env.router.route_fec_tx(valid));
        CHECK(env.link(0).sent.size() == 1);
        CHECK(env.link(1).sent.empty());
        if (env.link(0).sent.size() == 1) {
            PacketView v{};
            CHECK(multipath::packet_decode(env.link(0).sent[0].data(),
                                           env.link(0).sent[0].size(), v));
            CHECK(v.common_header.type == PacketType::FEC);
            CHECK(v.common_header.link_id == 0);
        }
    }

    // Non-last Active link is preferred for FEC.
    {
        RouterEnv env;
        env.add_link(0, static_cast<uint8_t>(multipath::kCapVideo |
                                             multipath::kCapFec));
        env.add_link(1, static_cast<uint8_t>(multipath::kCapVideo |
                                             multipath::kCapFec));
        env.confirm_link(0, 100u);
        env.confirm_link(1, 100u);
        env.clear_sent();

        const uint8_t payload[2] = {5, 6};
        CHECK(env.router.route_video_tx(payload, sizeof(payload), 31u));
        CHECK(env.router.route_video_tx(payload, sizeof(payload), 32u));
        CHECK(env.link(1).sent.size() == 1);
        env.clear_sent();

        CHECK(env.router.route_fec_tx(valid));
        CHECK(env.link(0).sent.size() == 1);
        CHECK(env.link(1).sent.empty());
    }

    // No other Active link: fall back to non-last Degraded link.
    {
        RouterEnv env(nullptr, 4, degraded_probe_cfg());
        env.add_link(0, static_cast<uint8_t>(multipath::kCapVideo |
                                             multipath::kCapFec));
        env.add_link(1, multipath::kCapFec);
        env.confirm_link(0, 100u);
        env.confirm_link(1, 100u, true);
        env.clear_sent();

        const uint8_t payload[2] = {7, 8};
        CHECK(env.router.route_video_tx(payload, sizeof(payload), 41u));
        env.clear_sent();

        CHECK(env.router.route_fec_tx(valid));
        CHECK(env.link(0).sent.empty());
        CHECK(env.link(1).sent.size() == 1);
        if (env.link(1).sent.size() == 1) {
            PacketView v{};
            CHECK(multipath::packet_decode(env.link(1).sent[0].data(),
                                           env.link(1).sent[0].size(), v));
            CHECK(v.common_header.type == PacketType::FEC);
            CHECK(v.common_header.link_id == 1);
        }
    }

    // Only last_video_link_ remains: FEC falls back to that same link.
    {
        RouterEnv env;
        env.add_link(0, static_cast<uint8_t>(multipath::kCapVideo |
                                             multipath::kCapFec));
        env.confirm_link(0, 100u);
        env.clear_sent();

        const uint8_t payload[2] = {9, 10};
        CHECK(env.router.route_video_tx(payload, sizeof(payload), 51u));
        env.clear_sent();

        CHECK(env.router.route_fec_tx(valid));
        CHECK(env.link(0).sent.size() == 1);
        if (env.link(0).sent.size() == 1) {
            PacketView v{};
            CHECK(multipath::packet_decode(env.link(0).sent[0].data(),
                                           env.link(0).sent[0].size(), v));
            CHECK(v.common_header.type == PacketType::FEC);
            CHECK(v.common_header.link_id == 0);
        }
    }
}

}  // namespace

int main() {
    section("1. Golden Bytes");
    run("integer big-endian codec", test_golden_integer_codec);
    run("common header wire format", test_golden_common_header);
    run("FEC header wire format", test_golden_fec_header);
    run("full CTRL packet bytes", test_golden_ctrl_packet);
    run("full FEC packet bytes", test_golden_fec_packet);
    run("full PROBE packet bytes", test_golden_probe_packet);

    section("2. Round-trip");
    run("common header round-trip (all types)", test_roundtrip_common_header_all_types);
    run("FEC header round-trip", test_roundtrip_fec_header);
    run("packet encode -> decode (all types)", test_roundtrip_all_packet_types);
    run("view reuse clears FEC", test_packet_decode_view_reuse_clears_fec);

    section("3. Negative");
    run("validate packet type", test_negative_validate_packet_type);
    run("validate common header fields", test_negative_validate_common_header_fields);
    run("validate FEC header", test_negative_validate_fec_header);
    run("header codec rejects null / bad version", test_negative_decode_header_rejections);
    run("packet_decode rejects bad input", test_negative_packet_decode_rejects_bad_input);
    run("packet_encode rejects bad input", test_negative_packet_encode_rejects_bad_input);

    section("4. Boundary");
    run("payload length limits per type", test_boundary_validate_payload_lengths);
    run("header buffer limits", test_boundary_header_buffer_limits);
    run("max payload sizes (total 1200)", test_boundary_max_payloads);
    run("link id / sequence / packet count limits", test_boundary_field_values);

    section("5. Robustness (run with -DMULTIPATH_SANITIZE=ON)");
    run("arbitrary and truncated buffers", test_sanitizer_arbitrary_and_truncated);

    section("6. UDP loopback (P2.2)");
    run("udp create / bind / sendto / recvfrom", test_udp_loopback_send_recv);
    run("udp SO_BINDTODEVICE", test_udp_bind_to_device);

    section("7. Protocol over UDP");
    run("encode -> UDP send/recv -> decode", test_protocol_over_udp);

    section("8. LinkManager probes, EWMA and link state (P2.5/P2.6)");
    run("EWMA config validation", test_linkmanager_ewma_config_validation);
    run("threshold config validation", test_linkmanager_threshold_config_validation);
    run("session id and send failure", test_linkmanager_session_and_send_failure);
    run("PROBE_ACK match and RTT", test_linkmanager_probe_ack_and_rtt);
    run("ACK rejections and duplicate_acks", test_linkmanager_ack_rejections);
    run("peer restart resets statistics", test_linkmanager_peer_restart);
    run("EWMA RTT/jitter update", test_linkmanager_ewma_update);
    run("20-sample loss window", test_linkmanager_loss_window);
    run("state thresholds and recovery", test_linkmanager_state_thresholds_and_recovery);
    run("RTT/jitter degrade and recover", test_linkmanager_rtt_jitter_thresholds);
    run("packet routing and PROBE reply", test_linkmanager_routing_and_probe_reply);
    run("remove link and get link state", test_linkmanager_remove_link_and_get_state);
    run("link caps storage and reset", test_linkmanager_link_caps);

    section("9. DedupWindow accept boundaries (P3)");
    run("initial state, first accept and reset", test_dedup_initial_state_and_reset);
    run("duplicates and monotonic advance", test_dedup_duplicates_and_monotonic_advance);
    run("backward offsets 1..63 and >=64", test_dedup_backward_window_offsets);
    run("forward jumps 1..63 and bitmap shifts", test_dedup_forward_jump_offsets);
    run("forward jumps >=64 reset window", test_dedup_forward_jump_window_reset);
    run("full window and sliding expiry", test_dedup_full_window_and_sliding_expiry);
    run("sequence wrap-around", test_dedup_sequence_wrap);
    run("half-range forward/backward boundary", test_dedup_half_range_boundary);
    run("reference model randomized comparison", test_dedup_reference_model);

    section("10. TrafficRouter CTRL RX (P3)");
    run("normal delivery and duplicates", test_ctrl_normal_delivery_and_duplicates);
    run("out-of-order and old packet edges", test_ctrl_out_of_order_and_old_packet_edges);
    run("sequence wrap-around", test_ctrl_sequence_wrap);
    run("invalid packets are dropped", test_ctrl_invalid_packets_are_dropped);
    run("null deliver callback dropped", test_ctrl_null_deliver_callback_is_dropped);
    run("session unconfirmed", test_ctrl_session_unconfirmed);
    run("peer restart resets dedup", test_ctrl_peer_restart_resets_dedup);
    run("stale session keeps window", test_ctrl_stale_session_does_not_touch_window);
    run("duplicate across links", test_ctrl_duplicate_across_links_same_session);
    run("LinkManager handler routes to router", test_ctrl_lm_handler_routes_to_engine);
    run("CTRL RX uses local link id", test_ctrl_rx_uses_local_link_id);

    section("11. TrafficRouter control TX (P3)");
    run("dual-link Active + Active", test_ctrl_send_dual_active);
    run("Active + Degraded redundancy", test_ctrl_send_active_and_degraded);
    run("sequence increments once per send", test_ctrl_send_sequence_monotonic);
    run("link state filtering", test_ctrl_send_state_filtering);
    run("single-link send failure fallback", test_ctrl_send_transport_failure);
    run("parameter and max payload validation", test_ctrl_send_parameter_validation);
    run("zero-length payload rejected", test_ctrl_send_zero_length_payload_rejected);
    run("end-to-end A dual-send -> B dedup", test_ctrl_send_end_to_end_dedup);

    section("12. TrafficRouter integration (P4)");
    run("link selection cap filter and state layers", test_link_selection_cap_filters_and_layers);
    run("CTRL RX dispatch and DATA RX passthrough", test_traffic_router_ctrl_rx_dispatch);
    run("ctrl/video cap filter and Active priority", test_traffic_router_ctrl_video_cap_filter_priority);
    run("video seq round-robin and FEC avoids last link", test_traffic_router_fec_avoids_last_video_link);
    run("video degraded fallback", test_traffic_router_video_degraded_fallback);
    run("single-link FEC fallback", test_traffic_router_single_link_fec_fallback);
    run("fec caps priority and boundary validation", test_traffic_router_fec_caps_priority_and_validation);
    run("empty link guard", test_traffic_router_empty_links);
    run("reset clears routing state", test_traffic_router_reset_state);

    std::printf("\n%d/%d checks passed\n", g_checks - g_failed, g_checks);
    return g_failed == 0 ? 0 : 1;
}
