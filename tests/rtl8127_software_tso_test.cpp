/* SPDX-License-Identifier: GPL-2.0-only */
#include "../RTL8127Dext/RTL8127Dext/RTL8127SoftwareTso.h"

#include <assert.h>
#include <vector>

static void testIPv4()
{
    constexpr uint32_t tcpOffset = 34;
    constexpr uint32_t headerLength = tcpOffset + 32;  // TCP timestamps
    constexpr uint32_t mss = 8948;
    std::vector<uint8_t> frame(headerLength + 2 * mss + 31);
    rtl8127WriteBE16(frame.data() + 12, 0x0800);
    uint8_t *ip = frame.data() + 14;
    ip[0] = 0x45;
    ip[9] = 6;
    rtl8127WriteBE16(ip + 4, 0xfffe);
    rtl8127WriteBE16(ip + 6, 0x4000);  // Don't Fragment
    rtl8127WriteBE16(ip + 10, 0xabcd);
    uint8_t *tcp = frame.data() + tcpOffset;
    rtl8127WriteBE16(tcp + 4, 0xffff);
    rtl8127WriteBE16(tcp + 6, 0xfffc);
    tcp[12] = 0x80;
    tcp[13] = 0x99;  // CWR, ACK, PSH, FIN
    rtl8127WriteBE16(tcp + 16, 0xabcd);
    tcp[20] = 8;  // TCP timestamp option

    RTL8127TsoPlan plan;
    assert(rtl8127PlanSoftwareTso(frame.data(), (uint32_t)frame.size(), 9000, mss, true, plan));
    assert(plan.headerLength == headerLength && plan.tcpOffset == tcpOffset);
    assert(plan.segmentSize == mss && plan.segmentCount == 3);

    uint8_t header[RTL8127TsoPlan::kHeaderSlotSize];
    rtl8127BuildTsoHeader(header, frame.data(), plan, 0, 0, mss);
    assert(rtl8127ReadBE16(header + 16) == 9000);
    assert(rtl8127ReadBE16(header + 18) == 0xfffe);
    assert(rtl8127ReadBE16(header + 20) == 0x4000);
    assert(rtl8127ReadBE16(header + 24) == 0);
    assert(header[tcpOffset + 13] == 0x90);

    rtl8127BuildTsoHeader(header, frame.data(), plan, 1, mss, mss);
    assert(rtl8127ReadBE16(header + 18) == 0xffff);
    assert(header[tcpOffset + 13] == 0x10);
    assert(rtl8127ReadBE16(header + tcpOffset + 4) == 0);
    assert(rtl8127ReadBE16(header + tcpOffset + 6) == mss - 4);

    rtl8127BuildTsoHeader(header, frame.data(), plan, 2, 2 * mss, 31);
    assert(rtl8127ReadBE16(header + 16) == 83);
    assert(rtl8127ReadBE16(header + 18) == 0);
    assert(header[tcpOffset + 13] == 0x19);
    assert(rtl8127ReadBE16(header + tcpOffset + 6) == 2 * mss - 4);
    assert(rtl8127ReadBE16(header + tcpOffset + 16) == 0);
    assert(header[tcpOffset + 20] == 8);
    assert(tcp[13] == 0x99 && rtl8127ReadBE16(tcp + 16) == 0xabcd);

    // A smaller local MTU still bounds each generated frame.
    assert(rtl8127PlanSoftwareTso(frame.data(), (uint32_t)frame.size(), 1500, mss, true, plan));
    assert(plan.segmentSize == 1448);
    assert(!rtl8127PlanSoftwareTso(frame.data(), headerLength - 1, 9000, mss, true, plan));
    assert(!rtl8127PlanSoftwareTso(frame.data(), (uint32_t)frame.size(), 52, mss, true, plan));
    assert(!rtl8127PlanSoftwareTso(frame.data(), (uint32_t)frame.size(), 9000, 0, true, plan));
    ip[6] = 0x20;
    assert(!rtl8127PlanSoftwareTso(frame.data(), (uint32_t)frame.size(), 9000, mss, true, plan));
}

static void testIPv6()
{
    constexpr uint32_t tcpOffset = 54;
    constexpr uint32_t headerLength = tcpOffset + 20;
    constexpr uint32_t mss = 8940;
    std::vector<uint8_t> frame(headerLength + 3 * mss);
    rtl8127WriteBE16(frame.data() + 12, 0x86dd);
    frame[14] = 0x60;
    frame[20] = 6;
    frame[tcpOffset + 12] = 0x50;
    frame[tcpOffset + 13] = 0x18;

    RTL8127TsoPlan plan;
    assert(rtl8127PlanSoftwareTso(frame.data(), (uint32_t)frame.size(), 9000, mss, false, plan));
    assert(plan.ipv4 == false && plan.headerLength == headerLength && plan.segmentCount == 3);
    uint8_t header[RTL8127TsoPlan::kHeaderSlotSize];
    rtl8127BuildTsoHeader(header, frame.data(), plan, 2, 2 * mss, mss);
    assert(rtl8127ReadBE16(header + 18) == 8960);
    assert(rtl8127ReadBE16(header + tcpOffset + 6) == 2 * mss);
    assert(header[tcpOffset + 13] == 0x18);

    frame[20] = 44;  // IPv6 fragment extension header
    assert(!rtl8127PlanSoftwareTso(frame.data(), (uint32_t)frame.size(), 9000, mss, false, plan));
}

int main()
{
    testIPv4();
    testIPv6();
}
