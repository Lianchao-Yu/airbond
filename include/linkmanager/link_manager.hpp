#pragma once
#include <cstdint>
#include <string>
#include <chrono>
#include <netinet/in.h>

namespace multipath
{
    //config the link setup, including ip,id,etc
    struct LinkConfig
    {
        uint8_t link_id = 0;  // eth0=0, wlan0=1
        std::string iface;    // "eth0"
        std::string local_ip; // "10.77.0.1"
        std::string peer_ip;  // "10.77.0.2"
    };
    struct linkStatusView
    {
    };

    class LinkManager
    {
    public:
        

    private:

};
} // namespace multipath