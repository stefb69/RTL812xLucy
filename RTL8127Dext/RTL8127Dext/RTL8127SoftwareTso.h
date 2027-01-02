/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RTL8127_SOFTWARE_TSO_H
#define RTL8127_SOFTWARE_TSO_H

#include <stdint.h>
#include <string.h>

struct RTL8127TsoPlan {
    static constexpr uint32_t kEthernetHeader = 14;
    static constexpr uint32_t kHeaderSlotSize = 144;  // Ethernet + up to 60 B each of IPv4 and TCP, aligned
    uint32_t headerLength;
    uint32_t tcpOffset;
    uint32_t payloadLength;
    uint32_t segmentSize;
    uint32_t segmentCount;
    bool ipv4;
};

static inline uint16_t rtl8127ReadBE16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static inline void rtl8127WriteBE16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static inline bool rtl8127PlanSoftwareTso(const uint8_t *frame, uint32_t length,
                                         uint32_t mtu, uint32_t mss, bool ipv4,
                                         RTL8127TsoPlan &plan)
{
    constexpr uint32_t eth = RTL8127TsoPlan::kEthernetHeader;
    const uint32_t minIPLength = ipv4 ? 20 : 40;
    if (!mss || length < eth + minIPLength + 20 ||
        rtl8127ReadBE16(frame + 12) != (ipv4 ? 0x0800 : 0x86dd))
        return false;

    const uint8_t *ip = frame + eth;
    uint32_t ipLength = minIPLength;
    if (ipv4) {
        ipLength = (ip[0] & 0x0f) * 4;
        if ((ip[0] >> 4) != 4 || ipLength < minIPLength || ip[9] != 6 ||
            (rtl8127ReadBE16(ip + 6) & 0x3fff))  // Fragment offset or More Fragments
            return false;
    } else if ((ip[0] >> 4) != 6 || ip[6] != 6) {
        // Same fixed IPv6 layout as the hardware TSO path.
        return false;
    }

    const uint32_t tcpOffset = eth + ipLength;
    if (length < tcpOffset + 20)
        return false;
    const uint8_t *tcp = frame + tcpOffset;
    const uint32_t tcpLength = (tcp[12] >> 4) * 4;
    const uint32_t headerLength = tcpOffset + tcpLength;
    if (tcpLength < 20 || headerLength >= length || headerLength - eth >= mtu ||
        (tcp[13] & 0x26))  // SYN, RST and URG are not expected in a TSO batch
        return false;

    const uint32_t maxPayload = mtu - (headerLength - eth);
    const uint32_t segmentSize = mss < maxPayload ? mss : maxPayload;
    const uint32_t payloadLength = length - headerLength;
    plan = {headerLength, tcpOffset, payloadLength, segmentSize,
            1 + (payloadLength - 1) / segmentSize, ipv4};
    return true;
}

// Copy only the headers. The payload remains in the original DMA buffer.
static inline void rtl8127BuildTsoHeader(uint8_t *header, const uint8_t *frame,
                                        const RTL8127TsoPlan &plan, uint32_t index,
                                        uint32_t offset, uint32_t length)
{
    constexpr uint32_t eth = RTL8127TsoPlan::kEthernetHeader;
    memcpy(header, frame, plan.headerLength);
    uint8_t *ip = header + eth;
    const uint32_t ipPacketLength = plan.headerLength - eth + length;
    if (plan.ipv4) {
        rtl8127WriteBE16(ip + 2, (uint16_t)ipPacketLength);
        rtl8127WriteBE16(ip + 4, (uint16_t)(rtl8127ReadBE16(ip + 4) + index));
        rtl8127WriteBE16(ip + 10, 0);
    } else {
        rtl8127WriteBE16(ip + 4, (uint16_t)(ipPacketLength - 40));
    }

    uint8_t *tcp = header + plan.tcpOffset;
    // Add the bytes sent so far to the initial sequence number, modulo 2^32.
    const uint32_t low = rtl8127ReadBE16(tcp + 6) + offset;
    rtl8127WriteBE16(tcp + 4, (uint16_t)(rtl8127ReadBE16(tcp + 4) + (low >> 16)));
    rtl8127WriteBE16(tcp + 6, (uint16_t)low);
    if (index != 0)
        tcp[13] &= ~0x80;  // CWR goes on the first segment only.
    if (index + 1 != plan.segmentCount)
        tcp[13] &= ~0x09;  // FIN and PSH go on the last segment only.
    rtl8127WriteBE16(tcp + 16, 0);  // The NIC fills the checksums for each frame.
}

#endif
