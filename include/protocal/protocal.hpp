#pragma once

#include <cstdint>
#include <cstddef>
#include <array>
#include <optional>

namespace multipath
{

    constexpr uint8_t PROTOCOL_VERSION = 1;
    constexpr std::size_t MAX_LINKS = 8;  //0-7
    constexpr std::size_t MAX_UDP_PAYLOAD = 1200;
    constexpr std::size_t COMMON_HEADER_SIZE = 13;
    constexpr std::size_t FEC_HEADER_SIZE = 7;
    constexpr std::size_t PROBE_ACK_PAYLOAD_SIZE = sizeof(uint32_t); // echoed_session_id (big-endian)
    constexpr std::size_t MAX_CTRL_PAYLOAD = MAX_UDP_PAYLOAD - COMMON_HEADER_SIZE;
    constexpr std::size_t MAX_VIDEO_PAYLOAD = MAX_UDP_PAYLOAD - COMMON_HEADER_SIZE - FEC_HEADER_SIZE;
    constexpr std::size_t MAX_FEC_PAYLOAD = MAX_UDP_PAYLOAD - COMMON_HEADER_SIZE - FEC_HEADER_SIZE;
    constexpr uint8_t MAX_FEC_GROUP_SIZE = 4;

    enum class PacketType : uint8_t
    {
        CTRL = 1,
        VIDEO = 2,
        FEC = 3,
        PROBE = 4,
        PROBE_ACK = 5
    };

    // PROBE_ACK conventions (only PROBE_ACK has these exceptions):
    //  - common_header.type_seq : copy the acknowledged PROBE's type_seq as-is
    //    (the responder does not allocate a new ACK sequence)
    //  - common_header.session_id and link_id : still identify the responder
    //  - payload : PROBE_ACK_PAYLOAD_SIZE bytes, big-endian echoed_session_id
    //    of the PROBE sender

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
    
    //packerview is constructed for receiver to use
    struct PacketView
    {
        CommonHeader common_header;
        std::optional<FecHeader> fec_header;


        //Notice: The data which pointed by payload is read-only but the payload pointer itself is editable
        // `payload` points to the first byte after the common header.
        // For FEC packets it points at the 7 B FEC Header: XOR data starts at
        // payload + FEC_HEADER_SIZE with length payload_length - FEC_HEADER_SIZE.
        const uint8_t *payload = nullptr;
        bool has_fec_header() const noexcept
        {
            return common_header.type == PacketType::FEC;
        }
    };

    //packetsend is constructed for sender to use
    struct PacketSend
    {
        CommonHeader common_header{};
        std::optional<FecHeader> fec_header;
        const uint8_t *data = nullptr; //*data is point to the data follow the each header [common_header][fec_header]->[data]
        std::size_t data_size = 0;      //data_size is the length of data [common_header][fec_header]->[data] 
    };

    // Encode and decode functions for common header and FEC header
    bool encode_common_header(
        const CommonHeader &header,
        uint8_t *buffer,
        std::size_t buffer_size) noexcept;

    bool decode_common_header(
        const uint8_t *buffer,
        std::size_t buffer_size,
        CommonHeader &header) noexcept;

    bool encode_fec_header(
        const FecHeader &header,
        uint8_t *buffer,
        std::size_t buffer_size) noexcept;

    bool decode_fec_header(
        const uint8_t *buffer,
        std::size_t buffer_size,
        FecHeader &header) noexcept;

    bool validate_packet_type(PacketType type) noexcept;

    bool validate_common_header(
        const CommonHeader &header) noexcept;

    bool validate_fec_header(
        const FecHeader &header) noexcept;

    //Packet endode/decode functions
    bool packet_decode(const uint8_t *udp_buffer, std::size_t udp_buffer_size, PacketView &view) noexcept;
    bool packet_encode(const PacketSend &packet, uint8_t *udp_buffer, std::size_t udp_buffer_size) noexcept;
    bool write_uint32(uint8_t *buffer, uint32_t value) noexcept;       // write 4 bytes to buffer in big-endian order
    bool read_uint32(const uint8_t *buffer, uint32_t &value) noexcept; // read 4 bytes from buffer in big-endian order
    bool write_uint16(uint8_t *buffer, uint16_t value) noexcept;       // write 2 bytes to buffer in big-endian order
    bool read_uint16(const uint8_t *buffer, uint16_t &value) noexcept; // read 2 bytes from buffer in big-endian order
}
