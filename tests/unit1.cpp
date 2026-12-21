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

#include "protocal/protocal.hpp"
#include "transport/udp_transport.hpp"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

namespace {

using multipath::CommonHeader;
using multipath::FecHeader;
using multipath::PacketType;
using multipath::PacketView;
using multipath::PacketSend;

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

    std::printf("\n%d/%d checks passed\n", g_checks - g_failed, g_checks);
    return g_failed == 0 ? 0 : 1;
}
