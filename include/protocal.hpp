#pragma once

#include <cstdint>
#include <cstddef>
#include <array>

namespace multipath
{

    constexpr uint8_t PROTOCOL_VERSION = 1;
    constexpr std::size_t MAX_LINKS = 8;
    constexpr std::size_t MAX_UDP_PAYLOAD = 1200;
    constexpr std::size_t COMMON_HEADER_SIZE = 13;
    constexpr std::size_t FEC_HEADER_SIZE = 7;
    constexpr std::size_t MAX_FEC_GROUP_SIZE = 4;
    constexpr std::size_t MAX_CTRL_PAYLOAD = MAX_UDP_PAYLOAD - COMMON_HEADER_SIZE;
    constexpr std::size_t MAX_VIDEO_PAYLOAD = MAX_UDP_PAYLOAD - COMMON_HEADER_SIZE - FEC_HEADER_SIZE;

    enum class PacketType : uint8_t
    {
        CTRL = 1,
        VIDEO = 2,
        FEC = 3,
        PROBE = 4,
        PROBE_ACK = 5
    };

    struct CommonHeader
    {
        uint8_t version = PROTOCOL_VERSION;
        PacketType type = PacketType::CTRL;
        uint32_t type_seq = 0;
        uint8_t link_id = 0;
        uint32_t session_id = 0;
        uint16_t payload_length = 0;
    };

    struct FecHeader
    {
        uint32_t base_seq = 0;
        uint8_t packet_count = 0;
        uint16_t length_xor = 0;
    };

    struct PacketView
    {
        CommonHeader common_header;
        const uint8_t* payload = nullptr; //Point to the segment after the common header. [common_header]-[FEC header][data]
        bool has_fec_header() const noexcept
        {
            return common_header.type == PacketType::FEC;
        }
    };
}
