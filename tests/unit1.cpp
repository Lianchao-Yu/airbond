// Unit tests for the protocol header codec (include/protocal.hpp).
//
// Deliberately framework-free: a failing CHECK prints its source line and
// bumps a counter; main() returns non-zero if anything failed, so ctest sees it.

#include "protocal.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

using multipath::CommonHeader;
using multipath::FecHeader;
using multipath::PacketType;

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

void fill(uint8_t* buf, std::size_t n, uint8_t value) {
    for (std::size_t i = 0; i < n; ++i) buf[i] = value;
}

bool all_equal(const uint8_t* buf, std::size_t n, uint8_t value) {
    for (std::size_t i = 0; i < n; ++i)
        if (buf[i] != value) return false;
    return true;
}

// A valid header with recognisable values; individual tests override one field.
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

// ---------------------------------------------------------------- integer helpers

void test_uint16_codec() {
    const uint16_t values[] = {0x0000, 0x0001, 0x00FF, 0x0100, 0x1234, 0xFFFF};
    for (uint16_t v : values) {
        uint8_t buf[2] = {};
        CHECK(multipath::write_uint16(buf, v));
        uint16_t back = 0;
        CHECK(multipath::read_uint16(buf, back));
        CHECK(back == v);
    }

    uint8_t buf[2] = {};
    multipath::write_uint16(buf, 0x1234);
    CHECK(buf[0] == 0x12 && buf[1] == 0x34);  // big-endian on the wire

    uint16_t out = 0xAAAA;
    CHECK(!multipath::read_uint16(nullptr, out));
    CHECK(out == 0xAAAA);  // output is untouched on failure
    CHECK(!multipath::write_uint16(nullptr, 1));
}

void test_uint32_codec() {
    // Includes values with the top bit set to catch sign-extension bugs.
    const uint32_t values[] = {0u, 1u, 0x01020304u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu};
    for (uint32_t v : values) {
        uint8_t buf[4] = {};
        CHECK(multipath::write_uint32(buf, v));
        uint32_t back = 0;
        CHECK(multipath::read_uint32(buf, back));
        CHECK(back == v);
    }

    uint8_t buf[4] = {};
    multipath::write_uint32(buf, 0x01020304u);
    CHECK(buf[0] == 0x01 && buf[1] == 0x02 && buf[2] == 0x03 && buf[3] == 0x04);

    uint32_t out = 0xAAAAAAAAu;
    CHECK(!multipath::read_uint32(nullptr, out));
    CHECK(out == 0xAAAAAAAAu);
    CHECK(!multipath::write_uint32(nullptr, 1));
}

// ---------------------------------------------------------------- common header

void test_common_header_wire_format() {
    // Layout: version(1) type(1) type_seq(4) link_id(1) session(4) payload_len(2)
    const std::array<uint8_t, 13> expected = {
        0x01, 0x01, 0x01, 0x02, 0x03, 0x04, 0x02,
        0xA1, 0xB2, 0xC3, 0xD4, 0x01, 0x02};

    std::array<uint8_t, 20> buf;
    fill(buf.data(), buf.size(), 0xEE);

    const CommonHeader in = sample_header();
    CHECK(multipath::encode_common_header(in, buf.data(), buf.size()));
    CHECK(std::memcmp(buf.data(), expected.data(), expected.size()) == 0);
    // Sentinel tail must be untouched: nothing written past 13 bytes.
    CHECK(all_equal(buf.data() + multipath::COMMON_HEADER_SIZE,
                    buf.size() - multipath::COMMON_HEADER_SIZE, 0xEE));

    // Decode into garbage; every field must be overwritten from the wire.
    CommonHeader out;
    out.version = 0;
    out.type = PacketType::PROBE;
    out.type_seq = 0;
    out.link_id = 0xFF;
    out.session_id = 0;
    out.payload_length = 0;
    CHECK(multipath::decode_common_header(buf.data(), multipath::COMMON_HEADER_SIZE, out));
    CHECK(out.version == in.version);
    CHECK(out.type == in.type);
    CHECK(out.type_seq == in.type_seq);
    CHECK(out.link_id == in.link_id);
    CHECK(out.session_id == in.session_id);
    CHECK(out.payload_length == in.payload_length);
}

void test_common_header_roundtrip_all_types() {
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

void test_common_header_buffer_limits() {
    const CommonHeader h = sample_header();

    uint8_t too_small[12] = {};
    CHECK(!multipath::encode_common_header(h, too_small, sizeof(too_small)));
    CHECK(!multipath::encode_common_header(h, nullptr, multipath::COMMON_HEADER_SIZE));

    uint8_t exact[13] = {};
    CHECK(multipath::encode_common_header(h, exact, sizeof(exact)));

    CommonHeader out;
    CHECK(!multipath::decode_common_header(exact, sizeof(exact) - 1, out));
    CHECK(!multipath::decode_common_header(nullptr, sizeof(exact), out));
    CHECK(multipath::decode_common_header(exact, sizeof(exact), out));
}

void test_decode_does_not_validate() {
    // Serialisation and validation are separate steps: an invalid version must
    // still round-trip through encode/decode, then be rejected by validate.
    CommonHeader in = sample_header();
    in.version = 9;

    uint8_t buf[multipath::COMMON_HEADER_SIZE] = {};
    CHECK(multipath::encode_common_header(in, buf, sizeof(buf)));

    CommonHeader out;
    CHECK(multipath::decode_common_header(buf, sizeof(buf), out));
    CHECK(out.version == 9);
    CHECK(!multipath::validate_common_header(out));
}

// ---------------------------------------------------------------- FEC header

void test_fec_header_wire_format() {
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

    FecHeader out;
    CHECK(multipath::decode_fec_header(buf.data(), multipath::FEC_HEADER_SIZE, out));
    CHECK(out.base_seq == in.base_seq);
    CHECK(out.packet_count == in.packet_count);
    CHECK(out.length_xor == in.length_xor);

    CHECK(!multipath::encode_fec_header(in, buf.data(), multipath::FEC_HEADER_SIZE - 1));
    CHECK(!multipath::decode_fec_header(buf.data(), multipath::FEC_HEADER_SIZE - 1, out));
    CHECK(!multipath::encode_fec_header(in, nullptr, multipath::FEC_HEADER_SIZE));
    CHECK(!multipath::decode_fec_header(nullptr, multipath::FEC_HEADER_SIZE, out));
}

// ---------------------------------------------------------------- validation

void test_validate_packet_type() {
    CHECK(multipath::validate_packet_type(PacketType::CTRL));
    CHECK(multipath::validate_packet_type(PacketType::VIDEO));
    CHECK(multipath::validate_packet_type(PacketType::FEC));
    CHECK(multipath::validate_packet_type(PacketType::PROBE));
    CHECK(multipath::validate_packet_type(PacketType::PROBE_ACK));

    CHECK(!multipath::validate_packet_type(static_cast<PacketType>(0)));
    CHECK(!multipath::validate_packet_type(static_cast<PacketType>(6)));
    CHECK(!multipath::validate_packet_type(static_cast<PacketType>(255)));
}

void test_validate_common_header_fields() {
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

void test_validate_payload_length_bounds() {
    struct PayloadCase {
        PacketType type;
        uint16_t length;
        bool valid;
    };
    // Upper bounds: CTRL/FEC 1200-13=1187, VIDEO 1200-13-7=1180.
    const PayloadCase cases[] = {
        {PacketType::CTRL, 0, false},    {PacketType::CTRL, 1, true},
        {PacketType::CTRL, 1187, true},  {PacketType::CTRL, 1188, false},

        {PacketType::VIDEO, 0, false},   {PacketType::VIDEO, 1, true},
        {PacketType::VIDEO, 1180, true}, {PacketType::VIDEO, 1181, false},

        {PacketType::FEC, 0, false},     {PacketType::FEC, 7, false},
        {PacketType::FEC, 8, true},      {PacketType::FEC, 1187, true},
        {PacketType::FEC, 1188, false},

        {PacketType::PROBE, 0, true},    {PacketType::PROBE, 1, false},
        {PacketType::PROBE_ACK, 0, true}, {PacketType::PROBE_ACK, 1, false},
    };

    for (const PayloadCase& c : cases) {
        CommonHeader h = sample_header();
        h.type = c.type;
        h.payload_length = c.length;
        CHECK(multipath::validate_common_header(h) == c.valid);
    }
}

void test_validate_fec_header() {
    FecHeader f;
    // Only 1..4 are allowed; 0 and anything above MAX_FEC_GROUP_SIZE are not.
    for (uint8_t count = 0; count <= 6; ++count) {
        f.packet_count = count;
        const bool expected = count >= 1 && count <= multipath::MAX_FEC_GROUP_SIZE;
        CHECK(multipath::validate_fec_header(f) == expected);
    }
    f.packet_count = 255;
    CHECK(!multipath::validate_fec_header(f));
}

void test_decode_rejects_short_buffers() {
    uint8_t buf[32] = {};
    for (std::size_t len = 0; len < multipath::COMMON_HEADER_SIZE; ++len) {
        CommonHeader h;
        CHECK(!multipath::decode_common_header(buf, len, h));
    }
    for (std::size_t len = 0; len < multipath::FEC_HEADER_SIZE; ++len) {
        FecHeader f;
        CHECK(!multipath::decode_fec_header(buf, len, f));
    }
}

}  // namespace

int main() {
    run("uint16 big-endian codec", test_uint16_codec);
    run("uint32 big-endian codec", test_uint32_codec);
    run("common header wire format", test_common_header_wire_format);
    run("common header round-trip (all types)", test_common_header_roundtrip_all_types);
    run("common header buffer limits", test_common_header_buffer_limits);
    run("decode does not validate", test_decode_does_not_validate);
    run("FEC header wire format", test_fec_header_wire_format);
    run("validate packet type", test_validate_packet_type);
    run("validate common header fields", test_validate_common_header_fields);
    run("validate payload length bounds", test_validate_payload_length_bounds);
    run("validate FEC header", test_validate_fec_header);
    run("decode rejects short buffers", test_decode_rejects_short_buffers);

    std::printf("\n%d/%d checks passed\n", g_checks - g_failed, g_checks);
    return g_failed == 0 ? 0 : 1;
}
