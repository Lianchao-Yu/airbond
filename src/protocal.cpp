#include "protocal/protocal.hpp"
#include <cstring>
namespace multipath
{
    bool write_uint32(uint8_t *buffer, uint32_t value) noexcept // write 4 bytes to buffer in big-endian order
    {
        if (!buffer)
            return false;
        buffer[0] = static_cast<uint8_t>((value >> 24) & 0xFF);
        buffer[1] = static_cast<uint8_t>((value >> 16) & 0xFF);
        buffer[2] = static_cast<uint8_t>((value >> 8) & 0xFF);
        buffer[3] = static_cast<uint8_t>(value & 0xFF);
        return true;
    }
    bool read_uint32(const uint8_t *buffer, uint32_t &value) noexcept // read 4 bytes from buffer in big-endian order
    {
        if (!buffer)
            return false;
        value = (static_cast<uint32_t>(buffer[0]) << 24) |
                (static_cast<uint32_t>(buffer[1]) << 16) |
                (static_cast<uint32_t>(buffer[2]) << 8) |
                static_cast<uint32_t>(buffer[3]);
        return true;
    }
    bool write_uint16(uint8_t *buffer, uint16_t value) noexcept // write 2 bytes to buffer in big-endian order
    {
        if (!buffer)
            return false;
        buffer[0] = static_cast<uint8_t>(value >> 8);
        buffer[1] = static_cast<uint8_t>(value);
        return true;
    }
    bool read_uint16(const uint8_t *buffer, uint16_t &value) noexcept // read 2 bytes from buffer in big-endian order
    {
        if (!buffer)
            return false;
        value = (static_cast<uint16_t>(buffer[0]) << 8) | static_cast<uint16_t>(buffer[1]);
        return true;
    }

    bool encode_common_header(
        const CommonHeader &header,
        uint8_t *buffer,
        std::size_t buffer_size) noexcept
    {
        if (!buffer || buffer_size < COMMON_HEADER_SIZE)
            return false;
        buffer[0] = header.version;
        buffer[1] = static_cast<uint8_t>(header.type);
        write_uint32(buffer + 2, header.type_seq);
        buffer[6] = header.link_id;
        write_uint32(buffer + 7, header.session_id);
        write_uint16(buffer + 11, header.payload_length);
        return true;
    }

    // The *buffer point to the first 0 byte of UDP payload
    // The buffer_size represent the lenth of whole UDP packet length
    bool decode_common_header(
        const uint8_t *buffer,
        std::size_t buffer_size,
        CommonHeader &header) noexcept
    {
        if (!buffer || buffer_size < COMMON_HEADER_SIZE)
            return false;
        header.version = buffer[0];
        header.type = static_cast<PacketType>(buffer[1]);
        if (!read_uint32(buffer + 2, header.type_seq))
            return false;
        header.link_id = buffer[6];
        if (!read_uint32(buffer + 7, header.session_id))
            return false;
        if (!read_uint16(buffer + 11, header.payload_length))
            return false;
        return true;
    }

    bool encode_fec_header(
        const FecHeader &header,
        uint8_t *buffer,
        std::size_t buffer_size) noexcept
    {
        if (!buffer || buffer_size < FEC_HEADER_SIZE)
            return false;
        write_uint32(buffer, header.base_seq);
        buffer[4] = header.packet_count;
        write_uint16(buffer + 5, header.length_xor);
        return true;
    }

    // the *buffer point to the first 0 byte of FEC header,
    // buffer_size represent the length of payload after COMMON_HEADER
    bool decode_fec_header(
        const uint8_t *buffer,
        std::size_t buffer_size,
        FecHeader &header) noexcept
    {
        if (!buffer || buffer_size < FEC_HEADER_SIZE)
            return false;
        if (!read_uint32(buffer, header.base_seq))
            return false;
        header.packet_count = buffer[4];
        if (!read_uint16(buffer + 5, header.length_xor))
            return false;
        return true;
    }

    bool validate_packet_type(PacketType type) noexcept
    {
        switch (type)
        {
        case PacketType::CTRL:
        case PacketType::VIDEO:
        case PacketType::FEC:
        case PacketType::PROBE:
        case PacketType::PROBE_ACK:
            return true;

        default:
            return false;
        }
    }

    bool validate_common_header(
        const CommonHeader &header) noexcept
    {
        if (!validate_packet_type(header.type))
            return false;
        if (header.version != PROTOCOL_VERSION)
            return false;
        if (header.link_id >= MAX_LINKS)
            return false;

        switch (header.type)
        {
        case PacketType::CTRL:
            if (header.payload_length == 0 || header.payload_length > MAX_CTRL_PAYLOAD)
                return false;
            break;
        case PacketType::VIDEO:
            if (header.payload_length == 0 || header.payload_length > MAX_VIDEO_PAYLOAD)
                return false;
            break;
        case PacketType::FEC:
            if (header.payload_length <= FEC_HEADER_SIZE || header.payload_length > MAX_UDP_PAYLOAD - COMMON_HEADER_SIZE)
                return false;
            break;
        case PacketType::PROBE:
            if (header.payload_length != 0)
                return false;
            break;
        case PacketType::PROBE_ACK:
            if (header.payload_length != PROBE_ACK_PAYLOAD_SIZE)
                return false;
            break;
        default:
            return false;
        }
        return true;
    }

    bool validate_fec_header(
        const FecHeader &header) noexcept
    {
        if (header.packet_count > MAX_FEC_GROUP_SIZE || header.packet_count == 0)
            return false;
        return true;
    }

    // Decodes and validates a complete UDP datagram,
    // including the common header and optional FEC header.
    //
    // On success, updates view with the decoded packet.
    // On failure, leaves view unchanged.
    //
    // The payload is not copied. The caller must ensure
    // that udp_buffer remains valid while view is in use.
    // udp_buffer_size:actual packet size
    bool packet_decode(const uint8_t *udp_buffer, std::size_t udp_buffer_size, PacketView &view) noexcept
    {
        // 1. Substract and validate the common header
        PacketView tempView{};
        if (!udp_buffer || udp_buffer_size > MAX_UDP_PAYLOAD || udp_buffer_size < COMMON_HEADER_SIZE)
            return false; // Check udp packet
        if (!decode_common_header(udp_buffer, udp_buffer_size, tempView.common_header))
            return false; // decode common header
        if (!validate_common_header(tempView.common_header))
            return false; // validate common header
        if (tempView.common_header.payload_length != udp_buffer_size - COMMON_HEADER_SIZE)
            return false; // double check the packet length

        // 2. Case FEC type packet
        tempView.payload = udp_buffer + COMMON_HEADER_SIZE; // point to the first 0 byte after Common_Header
        if (tempView.common_header.type == PacketType::FEC)
        {
            FecHeader fecHeader{};
            if (!decode_fec_header(udp_buffer + COMMON_HEADER_SIZE, udp_buffer_size - COMMON_HEADER_SIZE, fecHeader))
                return false;
            if (!validate_fec_header(fecHeader))
                return false;
            tempView.fec_header = fecHeader;
        }
        view = tempView;
        return true;
    }

/**
 * Encodes a complete MultiPath packet into a UDP payload. 
 * Performs all validation internally.
 *
 * @param packet Input packet, read-only, not retained. fec_header must be set iff
 *               type == PacketType::FEC; payload_length must equal data_size +
 *               (is_fec ? FEC_HEADER_SIZE : 0); data must hold data_size bytes when > 0.
 * 
 * @param udp_buffer Output buffer, non-null, not overlapping packet.data. Byte 0 is
 *                   the first byte of the common header. Contents undefined on failure.
 * 
 * @param udp_buffer_size Capacity of udp_buffer in bytes, at least
 *                        COMMON_HEADER_SIZE + payload_length.
 * @note Encode funtion will not process big/small endian for the payload, you need to convert it to an appropriate format.
 * @return true on success; false if the buffer is null/too small or the packet is invalid.
 */
    bool packet_encode(const PacketSend &packet,
                       uint8_t *udp_buffer, std::size_t udp_buffer_size) noexcept
    {
        std::size_t offset = 0;
        // ============== Validate ======================

        // check packet size
        if (!udp_buffer || udp_buffer_size < packet.common_header.payload_length + COMMON_HEADER_SIZE)
            return false;
        // validate common header
        if (!validate_common_header(packet.common_header))
            return false;
        // validate fec header
        const bool is_fec = packet.common_header.type == PacketType::FEC;
        if (is_fec != packet.fec_header.has_value())
            return false;
        if (is_fec && !validate_fec_header(packet.fec_header.value()))
            return false;

        // Calculate header size
        const std::size_t header_size = COMMON_HEADER_SIZE + (is_fec ? FEC_HEADER_SIZE : 0);

        // data length check
        if (packet.data_size > MAX_UDP_PAYLOAD - header_size)
            return false; // ensure the length is less than limitation

        const std::size_t packet_size = header_size + packet.data_size;
        if (packet_size != packet.common_header.payload_length + COMMON_HEADER_SIZE)
            return false; // payload length consistancy check
        if (packet.data_size > 0 && !packet.data)
            return false; // check data exist

        // ============ Encode header =======================
        if (!encode_common_header(packet.common_header, udp_buffer + offset, udp_buffer_size))
            return false;
        offset += COMMON_HEADER_SIZE;
        if (is_fec)
        {
            if (!encode_fec_header(packet.fec_header.value(), udp_buffer + offset, udp_buffer_size - COMMON_HEADER_SIZE))
                return false; // encode fec header
            offset += FEC_HEADER_SIZE;
        }

        // if data exist
        if (packet.data_size > 0)
        {
            std::memcpy(udp_buffer + offset, packet.data, packet.data_size);
        }
        return true;
    }

} // namespace multipath
