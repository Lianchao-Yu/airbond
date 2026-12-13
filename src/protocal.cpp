#include "include/protocal.hpp"

namespace multipath
{
    bool write_uint32(uint8_t *buffer, uint32_t value) noexcept // write 4 bytes to buffer in big-endian order
    {
        if (!buffer) return false;
        buffer[0] = static_cast<uint8_t>((value >> 24) & 0xFF);
        buffer[1] = static_cast<uint8_t>((value >> 16) & 0xFF);
        buffer[2] = static_cast<uint8_t>((value >> 8) & 0xFF);
        buffer[3] = static_cast<uint8_t>(value & 0xFF);
        return true;    
    }
    bool read_uint32(const uint8_t *buffer, uint32_t &value) noexcept // read 4 bytes from buffer in big-endian order
    {
        if(!buffer) return false;
        value = (static_cast<uint32_t>(buffer[0]) << 24) |
                (static_cast<uint32_t>(buffer[1]) << 16) |
                (static_cast<uint32_t>(buffer[2]) << 8) |
                static_cast<uint32_t>(buffer[3]);
        return true;
    }
    bool write_uint16(uint8_t *buffer, uint16_t value) noexcept // write 2 bytes to buffer in big-endian order
    {
        if (!buffer) return false;
        buffer[0] = static_cast<uint8_t>(value>>8);
        buffer[1] = static_cast<uint8_t>(value);
        return true;    
    }
    bool read_uint16(const uint8_t *buffer, uint16_t &value) noexcept // read 2 bytes from buffer in big-endian order
    {
        if(!buffer) return false;
        value = (static_cast<uint16_t>(buffer[0]) <<8) | static_cast<uint16_t>(buffer[1]);
        return true;
    } 

    bool encode_common_header(
        const CommonHeader &header,
        uint8_t *buffer,
        std::size_t buffer_size) noexcept
    {
        if(!buffer || buffer_size < COMMON_HEADER_SIZE) return false;
        buffer[0] = header.version;
        buffer[1] = static_cast<uint8_t>(header.type);
        write_uint32(buffer + 2, header.type_seq);
        buffer[6] = header.link_id;
        write_uint32(buffer+7, header.session_id);
        write_uint16(buffer + 11, header.payload_length);
        return true;
    }

    bool decode_common_header(
        const uint8_t *buffer,
        std::size_t buffer_size,
        CommonHeader &header) noexcept
    {
        if(!buffer || buffer_size < COMMON_HEADER_SIZE) return false;
        header.version = buffer[0];
        header.type = static_cast<PacketType>(buffer[1]);
        if(! read_uint32(buffer + 2, header.type_seq)) return false;
        header.link_id = buffer[6];
        if(! read_uint32(buffer + 7, header.session_id)) return false;
        if(! read_uint16(buffer + 11, header.payload_length)) return false;
        return true;
    }

    bool encode_fec_header(
        const FecHeader &header,
        uint8_t *buffer,
        std::size_t buffer_size) noexcept
    {
        if(!buffer || buffer_size < FEC_HEADER_SIZE) return false;
        write_uint32(buffer, header.base_seq);
        buffer[4] = header.packet_count;
        write_uint16(buffer + 5, header.length_xor);
        return true;
    }

    bool decode_fec_header(
        const uint8_t *buffer,
        std::size_t buffer_size,
        FecHeader &header) noexcept
    {
        if(!buffer || buffer_size < FEC_HEADER_SIZE) return false;
        if(!read_uint32(buffer, header.base_seq)) return false;
        header.packet_count = buffer[4];
        if(!read_uint16(buffer + 5, header.length_xor)) return false;
        return true;
    }

} // namespace multipath