/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * RTL8127Driver.cpp -- DriverKit (dext) driver for the Realtek RTL8127
 * 10GbE PCIe family, including the RTL8127ATF fiber (SFP+) variant.
 *
 * Milestones D2-D5 (see docs/DEXT-PORT.md): full hardware bring-up through
 * the verbatim-compiled kext hardware layer (hw/RTL8127Hw.*), fiber SerDes
 * link with media reporting, NetworkingDriverKit datapath (packet pool +
 * submission/completion queues over the legacy descriptor rings), MSI
 * interrupt, checksum offloads.
 *
 * Datapath layout: all hardware mutation runs on the default dispatch
 * queue (interrupt handler, enable/disable). The NDK queue actions run on
 * framework threads and exchange packets with the interrupt side through
 * single-producer/single-consumer rings (txDoneFifo, rxDoneFifo,
 * rxFreeFifo) plus atomic counters, mirroring the lock layout that the
 * kext validated on real hardware.
 */

#include <os/log.h>
#include <time.h>
#include <stdio.h>

#include <DriverKit/IOLib.h>
#include <DriverKit/IOService.h>
#include <DriverKit/IODispatchQueue.h>
#include <DriverKit/IOInterruptDispatchSource.h>
#include <DriverKit/IOTimerDispatchSource.h>
#include <DriverKit/IOBufferMemoryDescriptor.h>
#include <DriverKit/IOMemoryMap.h>
#include <DriverKit/IODMACommand.h>
#include <DriverKit/OSCollections.h>
#include <PCIDriverKit/PCIDriverKit.h>
#include <NetworkingDriverKit/IOUserNetworkEthernet.h>
#include <NetworkingDriverKit/IOUserNetworkPacket.h>
#include <NetworkingDriverKit/IOUserNetworkPacketBufferPool.h>
#include <NetworkingDriverKit/IOUserNetworkPacketQueue.h>
#include <NetworkingDriverKit/IOUserNetworkTxSubmissionQueue.h>
#include <NetworkingDriverKit/IOUserNetworkTxCompletionQueue.h>
#include <NetworkingDriverKit/IOUserNetworkRxSubmissionQueue.h>
#include <NetworkingDriverKit/IOUserNetworkRxCompletionQueue.h>

#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip6.h>
#include <netinet/tcp.h>

/*
 * rtl812xx.h's LinkStatus enumerator collides with the NDK LinkStatus
 * type; rename it for this translation unit only.
 */
#define LinkStatus RtlHwLinkStatus
#include "hw/RTL8127Hw.h"
#undef LinkStatus

#include "RTL8127Driver.h"
#include "RTL8127TxBuffer.h"
#include "RTL8127SoftwareTso.h"

#define Log(fmt, ...) os_log(OS_LOG_DEFAULT, "RTL8127Dext: " fmt, ##__VA_ARGS__)

/* Descriptors, identical to the kext layouts (USE_NEW_TX_DESC). */
struct RtlDextTxDesc {
    UInt32 opts1;
    UInt32 opts2;
    UInt64 addr;
    UInt32 reserved[4];
};

struct RtlDextRxDesc {
    UInt32 opts1;
    UInt32 opts2;
    UInt64 addr;
};

#define kTxDescSize (kNumTxDesc * sizeof(struct RtlDextTxDesc))
#define kTxHeaderSize (kNumTxDesc * RTL8127TsoPlan::kHeaderSlotSize)
#define kRxDescSize (kNumRxDesc * sizeof(struct RtlDextRxDesc))
#define kStatSize   PAGE_SIZE

/*
 * Buffer sizing. One buffer per packet on both sides (the NDK packet API
 * exposes a single data pointer per packet), so:
 *  - RX buffers hold the largest frame the chip is allowed to receive:
 *    9000-byte MTU + VLAN Ethernet header + FCS, with headroom;
 *  - TX buffers bound the size of a TSO packet the stack may hand us,
 *    advertised through getTSOOptions().
 * The RX descriptor length field is 14 bits, so both fit.
 */
#define kMaxMtu         9000
#define kRxBufferSize   9216
#define kTxBufferSize   32768
#define kTsoMaxPacket   (kTxBufferSize - 256)
#define kRxPoolPackets  (kNumRxDesc + 512)
/* TX packets in flight are bounded by the pool, not the ring: 512 x 32 KB
 * (16 MB) covers many milliseconds at 10 Gbit/s and halves the TSO packet
 * rate compared to 16 KB buffers. */
#define kTxPoolPackets  kNumTxDesc  /* one packet per ring slot: with 512 the
                                     * pool ran dry under 8 parallel TX streams
                                     * (511 in flight, 4.5 Gbit/s) */
#define kNumTxQueues    4       /* one TX queue per service class: BE, BK, VI, VO */
/*
 * Bytes allowed in flight in the TX ring. The ring holds 1024 packets of up
 * to 32 KB, i.e. 32 MB / ~27 ms of queue at 10 Gbit/s; with many parallel
 * TCP streams that depth fills up, the netif's AQM overflows and the
 * streams collapse (8 x iperf3: 4.5 Gbit/s with thousands of retransmits,
 * 8.8 Gbit/s when the same streams are paced). A cap in packets does not
 * work either: 64 packets throttled the ACKs of 8 receive streams down to
 * 3 Gbit/s. So cap the queue in bytes: 4 MB is ~3.5 ms at line rate for bulk
 * TSO traffic and never a constraint for small frames.
 */
#define kTxInflightBytesLimit (4u * 1024u * 1024u)
#define kMacHdrLen      14
#define kIPv6HdrLen     40
#define kTxDescLenMask  0xFFFF
#define MSSShift_8125   18      /* MSS position in opts2, as in the kext */
#define kFifoCapacity   2048    /* power of two, > ring size */
#define kFifoMask       (kFifoCapacity - 1)

/* Lock-free single-producer/single-consumer packet FIFO. */
struct PacketFifo {
    IOUserNetworkPacket * volatile slots[kFifoCapacity];
    volatile UInt32 head;   /* consumer index */
    volatile UInt32 tail;   /* producer index */
};

static inline bool fifoPush(PacketFifo *f, IOUserNetworkPacket *p)
{
    UInt32 tail = f->tail;
    UInt32 next = (tail + 1) & kFifoMask;

    if (next == __atomic_load_n(&f->head, __ATOMIC_ACQUIRE))
        return false;

    f->slots[tail] = p;
    __atomic_store_n(&f->tail, next, __ATOMIC_RELEASE);
    return true;
}

static inline IOUserNetworkPacket *fifoPop(PacketFifo *f)
{
    UInt32 head = f->head;

    if (head == __atomic_load_n(&f->tail, __ATOMIC_ACQUIRE))
        return nullptr;

    IOUserNetworkPacket *p = f->slots[head];
    __atomic_store_n(&f->head, (head + 1) & kFifoMask, __ATOMIC_RELEASE);
    return p;
}

/* Diagnostic sample only: -1 means the consumer moved during every attempt. */
static int32_t fifoSampleDepth(PacketFifo *f)
{
    for (unsigned i = 0; i < 3; i++) {
        UInt32 head = __atomic_load_n(&f->head, __ATOMIC_ACQUIRE);
        UInt32 tail = __atomic_load_n(&f->tail, __ATOMIC_ACQUIRE);
        if (head == __atomic_load_n(&f->head, __ATOMIC_ACQUIRE))
            return (tail - head) & kFifoMask;
    }
    return -1;
}

struct RTL8127Driver_IVars {
    IOPCIDevice *pciDevice;
    DextPciConfig cfg;
    RTL8127Hw *hw;

    bool opened;
    bool fiberMode;
    bool interfaceEnabled;
    bool linkUp;

    IOMemoryDescriptor *barMd;
    IOMemoryMap *barMap;
    uint8_t barIndex;

    IODispatchQueue *workQueue;
    IOInterruptDispatchSource *intSource;
    OSAction *intAction;
    IOTimerDispatchSource *statsTimer;
    OSAction *statsAction;

    /* Datapath counters, logged every 5 s while the interface is enabled. */
    uint64_t txSubmitted, txCompleted, txDroppedFifo, txBytes, txTso, txPartial, txPartialFail;
    uint64_t txSoftwareTso, txSoftwareTsoFrames, txSoftwareTsoInvalid;
    uint64_t rxDelivered, rxErrors, rxDroppedFifo, rxRefillShort;
    uint64_t isrCount, isrRx, isrTx, isrTimer, isrLink;
    uint64_t rxStallIsrSample, rxStallDeliveredSample, rxStallRecoveries, linkGlitches;
    uint32_t lastIsrStatus;
    uint32_t txDebugLogged;
    uint32_t txSynLogged, rxSynLogged;
    uint32_t offLogged;
    uint32_t oddLogged;
    uint64_t txBadLen;
    uint64_t txDequeueCalls[kNumTxQueues];
    uint64_t txPerQueue[kNumTxQueues];
    uint64_t txNoLinkCalls, txNoLinkPackets, txNoSpaceCalls, txNoSpacePackets;
    uint64_t txNonzeroDataOffset;
    uint64_t txNonemptyCalls;
    uint64_t txCompletionCalls[kNumTxQueues], txCompletionPackets[kNumTxQueues];
    /* Work-queue diagnostics only; abort reclamation does not update them. */
    uint64_t txReclaimCalls, txReclaimNonempty, txReclaimedDescriptors;
    uint32_t txReclaimMaxBatch;
    uint32_t txDoneSampledMax[kNumTxQueues]; /* sampled after reclaim and at stats ticks */
    uint32_t mediaQueryLogged;


    /* Hardware tally block (chip-side counters), dumped every stats tick. */
    volatile RtlStatData *statData;
    bool tallyPending;

    /* Descriptor rings and stats block. */
    IOBufferMemoryDescriptor *txRingMd;
    IOBufferMemoryDescriptor *rxRingMd;
    IOBufferMemoryDescriptor *statMd;
    IODMACommand *txRingDma;
    IODMACommand *rxRingDma;
    IODMACommand *statDma;
    volatile RtlDextTxDesc *txRing;
    volatile RtlDextRxDesc *rxRing;

    /* NDK objects. One TX submission/completion pair per service class:
     * native (Skywalk) flows are enqueued by the netif to the queue of
     * their class and silently dropped when no queue of that class exists. */
    IOUserNetworkPacketBufferPool *txPool;
    IOUserNetworkPacketBufferPool *rxPool;
    IOUserNetworkTxSubmissionQueue *txSubQueues[kNumTxQueues];
    IOUserNetworkTxCompletionQueue *txCompQueues[kNumTxQueues];
    IOUserNetworkRxSubmissionQueue *rxSubQueue;
    IOUserNetworkRxCompletionQueue *rxCompQueue;
    IOLock *txLock;     /* the TX ring is shared by the per-class dequeue actions */

    /* Per-slot packets owned by the hardware rings, and the TX queue index
     * each TX packet came from (its completion goes back to that class). */
    IOUserNetworkPacket *txPkt[kNumTxDesc];
    uint8_t txPktQueue[kNumTxDesc];
    uint32_t txPktLen[kNumTxDesc];
    volatile SInt64 txInflightBytes;
    IOUserNetworkPacket *rxPkt[kNumRxDesc];

    /* Producer/consumer hand-off between interrupt and queue actions. */
    PacketFifo txDoneFifo[kNumTxQueues];
    PacketFifo txRejectedFifo[kNumTxQueues];  // TX submissions rejected on framework threads
    PacketFifo rxDoneFifo;
    PacketFifo rxFreeFifo;

    uint32_t mediaArray[8];
    uint32_t mediaCount;
    uint32_t currentMedia;

    /* Offloads the stack asked for (setHardwareAssists), TSO in particular. */
    bool tsoEnabled;

    /* One-shot warnings: a full hand-off FIFO means the framework thread
     * fell behind and we had to drop a packet/completion. Logged once per
     * direction to avoid spamming the datapath. */
    bool txDropWarned;
    bool rxDropWarned;
};

bool RTL8127Driver::init()
{
    if (!super::init())
        return false;

    ivars = IONewZero(RTL8127Driver_IVars, 1);
    if (!ivars)
        return false;

    ivars->hw = IONewZero(RTL8127Hw, 1);
    if (!ivars->hw)
        return false;

    /*
     * IONewZero() zero-fills the object without running its C++ default
     * member initializers. Every RTL8127Hw member is fine at zero except
     * the MTU: rtl812xInit() derives the chip's maximum receive size from
     * it (mtu + VLAN header + FCS), and with mtu == 0 RxMaxSize ends up at
     * 22 bytes -- the chip then rejects every frame. Seen on hardware as
     * "rx pkts 0" with the runt/oversize tally climbing.
     */
    ivars->hw->mtu = 1500;
    ivars->tsoEnabled = true;
    return true;
}

void RTL8127Driver::free()
{
    if (ivars) {
        OSSafeReleaseNULL(ivars->workQueue);
        IOSafeDeleteNULL(ivars->hw, RTL8127Hw, 1);
    }

    IOSafeDeleteNULL(ivars, RTL8127Driver_IVars, 1);
    super::free();
}

#pragma mark - DMA helpers

/*
 * Allocate a host buffer and map it for device DMA, returning the device
 * (DART) address. All device-visible memory must be mapped this way --
 * lesson learned the hard way in the kext bring-up.
 */
static kern_return_t allocDmaBuffer(RTL8127Driver *owner,
                                    IOPCIDevice *pci,
                                    uint64_t size,
                                    IOBufferMemoryDescriptor **outMd,
                                    IODMACommand **outCmd,
                                    void **outVirt,
                                    uint64_t *outIova)
{
    IOBufferMemoryDescriptor *md = nullptr;
    IODMACommand *cmd = nullptr;
    IOAddressSegment seg = {};
    IODMACommandSpecification spec = {};
    uint64_t flags = 0;
    uint32_t segCount = 1;
    kern_return_t ret;

    ret = IOBufferMemoryDescriptor::Create(kIOMemoryDirectionInOut, size, 256, &md);
    if (ret != kIOReturnSuccess)
        return ret;

    spec.options = kIODMACommandSpecificationNoOptions;
    spec.maxAddressBits = 64;

    ret = IODMACommand::Create(pci, kIODMACommandCreateNoOptions, &spec, &cmd);
    if (ret != kIOReturnSuccess) {
        md->release();
        return ret;
    }

    ret = cmd->PrepareForDMA(kIODMACommandPrepareForDMANoOptions, md, 0, size,
                             &flags, &segCount, &seg);
    if (ret != kIOReturnSuccess || segCount != 1) {
        cmd->release();
        md->release();
        return (ret != kIOReturnSuccess) ? ret : kIOReturnNoResources;
    }

    IOAddressSegment range = {};
    md->GetAddressRange(&range);

    *outMd = md;
    *outCmd = cmd;
    *outVirt = (void *)range.address;
    *outIova = seg.address;
    return kIOReturnSuccess;
}

static void freeDmaBuffer(IOBufferMemoryDescriptor **md, IODMACommand **cmd)
{
    if (*cmd) {
        (*cmd)->CompleteDMA(kIODMACommandCompleteDMANoOptions);
        (*cmd)->release();
        *cmd = nullptr;
    }
    if (*md) {
        (*md)->release();
        *md = nullptr;
    }
}

#pragma mark - TSO helpers

static inline uint16_t bswap16(uint16_t v) { return __builtin_bswap16(v); }

static bool tsoPayloadExceedsMSS(const uint8_t *frame, uint32_t len, uint32_t mss, bool ipv4)
{
    if (!mss || len <= kMacHdrLen + mss)
        return false;

    /* Use the same IP header layouts as prepareTSO4/6(). */
    uint32_t tcpOff = kMacHdrLen + (ipv4 ? (frame[kMacHdrLen] & 0x0f) * 4 : kIPv6HdrLen);
    if (len < tcpOff + sizeof(struct tcphdr))
        return false;

    uint32_t tcpHdrLen = (frame[tcpOff + 12] >> 4) * 4;  /* TCP data offset */
    return tcpHdrLen >= sizeof(struct tcphdr) && len > tcpOff + tcpHdrLen + mss;
}

/*
 * The RTL8125/8127 giant-send engine wants the TCP checksum field preloaded
 * with the pseudo-header checksum (addresses + protocol, no length), exactly
 * like the kext's prepareTSO4/6(). NDK packets carry the VLAN tag out of
 * band, so the L3 header always starts right after the 14-byte MAC header.
 * Returns the TCP header offset from the start of the frame.
 */
static uint32_t prepareTSO4(uint8_t *frame)
{
    struct ip *iph = (struct ip *)(frame + kMacHdrLen);
    uint32_t il = (uint32_t)(iph->ip_hl & 0x0f) << 2;
    struct tcphdr *th = (struct tcphdr *)((uint8_t *)iph + il);
    const uint16_t *addr = (const uint16_t *)&iph->ip_src;
    uint32_t csum = IPPROTO_TCP;

    for (int i = 0; i < 4; i++) {
        csum += bswap16(addr[i]);
        csum += (csum >> 16);
        csum &= 0xffff;
    }
    th->th_sum = bswap16((uint16_t)csum);
    return kMacHdrLen + il;
}

static uint32_t prepareTSO6(uint8_t *frame)
{
    struct ip6_hdr *ip6 = (struct ip6_hdr *)(frame + kMacHdrLen);
    struct tcphdr *th = (struct tcphdr *)((uint8_t *)ip6 + kIPv6HdrLen);
    uint16_t addr[16];      /* src + dst, 32 bytes at offset 8 of the header */
    uint32_t csum = IPPROTO_TCP;

    ip6->ip6_ctlun.ip6_un1.ip6_un1_plen = 0;
    memcpy(addr, (uint8_t *)ip6 + 8, sizeof(addr));
    for (int i = 0; i < 16; i++) {
        csum += bswap16(addr[i]);
        csum += (csum >> 16);
        csum &= 0xffff;
    }
    th->th_sum = bswap16((uint16_t)csum);
    return kMacHdrLen + kIPv6HdrLen;
}

/*
 * Partial checksum (kIOUserNetworkPacketTxCsumPartial): the stack asks for a
 * one's-complement sum of the bytes from `start` to the end of the frame,
 * stored at `stuff`, with the pseudo-header sum already seeded in place.
 * That is exactly what Apple's user-space TCP (libusrtcp, used by every
 * Network.framework client, from the code-signing timestamp service to
 * Safari) requests. For TCP and UDP over IPv4/IPv6 the chip's checksum
 * engine produces the same result, so map it to the hardware bits and
 * return true; anything else gets the sum computed here.
 */
static bool txPartialChecksum(uint8_t *frame, uint32_t len,
                              uint16_t start, uint16_t stuff, uint32_t *opts2)
{
    if (!frame || len < kMacHdrLen + 20)
        return false;

    uint16_t etherType = (uint16_t)(frame[12] << 8 | frame[13]);
    uint8_t proto = 0;
    uint32_t l4off = 0;

    if (etherType == 0x0800) {
        uint32_t ihl = (uint32_t)(frame[kMacHdrLen] & 0x0f) << 2;
        proto = frame[kMacHdrLen + 9];
        l4off = kMacHdrLen + ihl;
        if (proto == IPPROTO_TCP && stuff == l4off + 16) {
            *opts2 = (TxIPCS_C | TxTCPCS_C);
            return true;
        }
        if (proto == IPPROTO_UDP && stuff == l4off + 6) {
            *opts2 = (TxIPCS_C | TxUDPCS_C);
            return true;
        }
    } else if (etherType == 0x86DD) {
        proto = frame[kMacHdrLen + 6];
        l4off = kMacHdrLen + kIPv6HdrLen;
        if (proto == IPPROTO_TCP && stuff == l4off + 16) {
            *opts2 = (TxTCPCS_C | TxIPV6F_C | ((l4off & TCPHO_MAX) << TCPHO_SHIFT));
            return true;
        }
        if (proto == IPPROTO_UDP && stuff == l4off + 6) {
            *opts2 = (TxUDPCS_C | TxIPV6F_C | ((l4off & TCPHO_MAX) << TCPHO_SHIFT));
            return true;
        }
    }

    /* Software fallback: finish the sum the stack started. */
    if (start >= len || stuff + 2 > len)
        return false;
    uint32_t sum = 0;
    const uint8_t *p = frame + start;
    uint32_t n = len - start;
    while (n > 1) { sum += (uint32_t)(p[0] << 8 | p[1]); p += 2; n -= 2; }
    if (n) sum += (uint32_t)(p[0] << 8);
    /* fold in the seed already at `stuff` (it was included in the sum above,
     * which is what the stack expects: it seeds the field, we sum over it) */
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    uint16_t csum = (uint16_t)~sum;
    if (csum == 0 && proto == IPPROTO_UDP) csum = 0xffff;
    frame[stuff] = (uint8_t)(csum >> 8);
    frame[stuff + 1] = (uint8_t)csum;
    *opts2 = 0;
    return true;
}

/* Beta diagnostics: describe a TCP SYN/SYN-ACK frame (returns false if not one). */
static bool describeTcpSyn(const uint8_t *f, uint32_t len, char *out, size_t outLen)
{
    if (!f || len < 54) return false;
    uint16_t et = (uint16_t)(f[12] << 8 | f[13]);
    uint32_t l4; const char *v;
    if (et == 0x0800 && (f[14] >> 4) == 4 && f[23] == 6) {
        uint32_t ipHeaderLen = (f[14] & 0x0f) << 2;
        if (ipHeaderLen < 20 || (f[20] & 0x1f) || f[21]) return false;
        l4 = 14 + ipHeaderLen; v = "v4";
    }
    else if (et == 0x86DD && (f[14] >> 4) == 6 && f[20] == 6) { l4 = 54; v = "v6"; }
    else return false;
    if (len < l4 + 20) return false;
    uint32_t tcpHeaderLen = (f[l4 + 12] >> 4) << 2;
    if (tcpHeaderLen < 20 || tcpHeaderLen > len - l4) return false;
    uint8_t flags = f[l4 + 13];
    if (!(flags & TH_SYN)) return false;
    unsigned sport = (unsigned)(f[l4] << 8 | f[l4 + 1]);
    unsigned dport = (unsigned)(f[l4 + 2] << 8 | f[l4 + 3]);
    if (sport != 80 && dport != 80)
        return false;

    /* Verify the TCP checksum as it sits in the frame: full (0), or only
     * the pseudo-header seed (1), or something else (2). */
    uint32_t l4len = len - l4;
    uint32_t ph = 0;
    if (et == 0x0800) {
        for (int i = 0; i < 8; i += 2) ph += (uint32_t)(f[26 + i] << 8 | f[27 + i]);
    } else {
        for (int i = 0; i < 32; i += 2) ph += (uint32_t)(f[22 + i] << 8 | f[23 + i]);
    }
    ph += IPPROTO_TCP;
    uint32_t sumFull = ph + l4len, sumSeed = ph;
    const uint8_t *q = f + l4; uint32_t n = l4len;
    uint16_t field = (uint16_t)(f[l4 + 16] << 8 | f[l4 + 17]);
    while (n > 1) { sumFull += (uint32_t)(q[0] << 8 | q[1]); q += 2; n -= 2; }
    if (n) sumFull += (uint32_t)(q[0] << 8);
    while (sumFull >> 16) sumFull = (sumFull & 0xffff) + (sumFull >> 16);
    while (sumSeed >> 16) sumSeed = (sumSeed & 0xffff) + (sumSeed >> 16);
    int kind = ((uint16_t)sumFull == 0xffff || (uint16_t)sumFull == 0) ? 0 :
               (field == (uint16_t)sumSeed || field == (uint16_t)(sumSeed + l4len)) ? 1 : 2;
    snprintf(out, outLen, "%s %u>%u flags 0x%02x len %u csumfield 0x%04x kind %d", v, sport, dport, flags, len, field, kind);
    return true;
}

static const IOUserNetworkServiceClass kTxServiceClasses[kNumTxQueues] = {
    kIOUserNetworkPacketServiceClassBE,
    kIOUserNetworkPacketServiceClassBK,
    kIOUserNetworkPacketServiceClassVI,
    kIOUserNetworkPacketServiceClassVO,
};

static inline uint32_t txQueueIndex(RTL8127Driver_IVars *iv, IOUserNetworkPacketQueue *q)
{
    for (uint32_t i = 0; i < kNumTxQueues; i++)
        if ((IOUserNetworkPacketQueue *)iv->txSubQueues[i] == q ||
            (IOUserNetworkPacketQueue *)iv->txCompQueues[i] == q)
            return i;
    return 0;
}

#pragma mark - NDK queue actions

static inline void txWriteDescriptor(RTL8127Driver_IVars *iv, uint32_t index,
                                     uint64_t iova, uint32_t opts1, uint32_t opts2)
{
    if (index == kTxLastDesc)
        opts1 |= RingEnd;
    volatile RtlDextTxDesc *desc = &iv->txRing[index];
    desc->addr = OSSwapHostToLittleInt64(iova);
    desc->opts2 = OSSwapHostToLittleInt32(opts2);
    desc->opts1 = OSSwapHostToLittleInt32(opts1);
}

static void txSubmitSoftwareTso(RTL8127Driver_IVars *iv, IOUserNetworkPacket *pkt,
                                uint32_t qidx, const RTL8127TxBufferView &data,
                                const RTL8127TsoPlan &plan, uint32_t bytes)
{
    RTL8127Hw *hw = iv->hw;
    const uint32_t first = hw->txNextDescIndex;
    uint32_t index = first;
    uint8_t *headers = (uint8_t *)iv->txRing + kTxDescSize;
    const uint64_t headerIova = hw->txPhyAddr + kTxDescSize;
    const uint32_t opts2 = plan.ipv4 ? (TxIPCS_C | TxTCPCS_C)
        : (TxTCPCS_C | TxIPV6F_C | (plan.tcpOffset << TCPHO_SHIFT));

    for (uint32_t i = 0, offset = 0; i < plan.segmentCount; i++) {
        const uint32_t remaining = plan.payloadLength - offset;
        const uint32_t length = remaining < plan.segmentSize ? remaining : plan.segmentSize;
        const uint32_t slot = index * RTL8127TsoPlan::kHeaderSlotSize;
        rtl8127BuildTsoHeader(headers + slot, data.frame, plan, i, offset, length);

        iv->txPkt[index] = nullptr;
        txWriteDescriptor(iv, index, headerIova + slot,
                          plan.headerLength | FirstFrag | (i ? DescOwn : 0), opts2);
        index = (index + 1) & kTxDescMask;

        // Return the original NDK packet only when the final payload descriptor closes.
        const bool last = i + 1 == plan.segmentCount;
        iv->txPkt[index] = last ? pkt : nullptr;
        if (last) {
            iv->txPktQueue[index] = (uint8_t)qidx;
            iv->txPktLen[index] = bytes;
        }
        txWriteDescriptor(iv, index, data.iova + plan.headerLength + offset,
                          length | LastFrag | DescOwn, opts2);
        index = (index + 1) & kTxDescMask;
        offset += length;
    }

    __atomic_fetch_add(&iv->txInflightBytes, (SInt64)bytes, __ATOMIC_ACQ_REL);
    const uint32_t descriptors = plan.segmentCount * 2;
    hw->txNextDescIndex = index;
    hw->txTailPtr0 += descriptors;
    OSAddAtomic(-(SInt32)descriptors, &hw->txNumFreeDesc);
    wmb();
    const uint32_t opts1 = plan.headerLength | FirstFrag | DescOwn | (first == kTxLastDesc ? RingEnd : 0);
    iv->txRing[first].opts1 = OSSwapHostToLittleInt32(opts1);

    iv->txSoftwareTso++;
    iv->txSoftwareTsoFrames += plan.segmentCount;
    iv->txSubmitted++;
    iv->txBytes += plan.headerLength + plan.payloadLength;
}

static void txRejectPacket(RTL8127Driver_IVars *iv, IOUserNetworkPacket *pkt, uint32_t qidx)
{
    pkt->setCompletionStatus(kIOReturnBadArgument);
    if (!fifoPush(&iv->txRejectedFifo[qidx], pkt))
        iv->txPool->deallocatePacket(pkt);
}

/*
 * TX submission: the framework hands us packets to transmit. Runs on a
 * framework thread; only touches producer-side TX state.
 */
static uint32_t txDequeueAction(OSObject *target,
                                IOUserNetworkPacketQueue *queue,
                                IOUserNetworkPacket **packets,
                                uint32_t packetCount,
                                void *refCon)
{
    RTL8127Driver *driver = (RTL8127Driver *)target;
    RTL8127Driver_IVars *iv = driver->ivars;
    RTL8127Hw *hw = iv->hw;
    struct rtl8125_private *tp = &hw->linuxData;
    uint32_t accepted = 0;
    uint32_t qidx = txQueueIndex(iv, queue);
    bool rejected = false;

    IOLockLock(iv->txLock);
    uint64_t submittedBefore = iv->txSubmitted;
    iv->txDequeueCalls[qidx]++;
    iv->txPerQueue[qidx] += packetCount;
    /* Observe every offered packet, including those refused below. */
    for (uint32_t i = 0; i < packetCount; i++) {
        IOUserNetworkPacket *pkt = packets[i];
        size_t doff = pkt->getDataOff();
        if (doff) {
            iv->txNonzeroDataOffset++;
            if (iv->offLogged < 12) {
                iv->offLogged++;
                Log("tx offered with offset: q %u dataoff %zu memseg %llu len %u iova 0x%llx",
                    qidx, doff, pkt->getMemorySegmentOffset(), pkt->getDataLength(),
                    pkt->getDataIOVirtualAddress());
            }
        }
    }
    if (!iv->linkUp) {
        iv->txNoLinkCalls++;
        iv->txNoLinkPackets += packetCount;
        IOLockUnlock(iv->txLock);
        return 0;
    }
    for (uint32_t i = 0; i < packetCount; i++) {
        IOUserNetworkPacket *pkt = packets[i];
        uint32_t len = pkt->getDataLength();
        size_t dataOffset = pkt->getDataOff();
        RTL8127TxBufferView data;
        uint32_t cmd = 0, opts1, opts2 = 0;
        uint32_t index;
        const SInt32 freeDesc = __atomic_load_n(&hw->txNumFreeDesc, __ATOMIC_ACQUIRE);
        const SInt64 inflightBytes = __atomic_load_n(&iv->txInflightBytes, __ATOMIC_ACQUIRE);

        if (freeDesc <= 2 || inflightBytes >= (SInt64)kTxInflightBytesLimit) {
            iv->txNoSpaceCalls++;
            iv->txNoSpacePackets += packetCount - i;
            break;
        }

        /* Native Ethernet flows can retain two padding bytes before L2.
         * The VA/IOVA getters return the buffer base, not the frame start. */
        if (len < kMacHdrLen ||
            !rtl8127TxBufferView(pkt->getDataVirtualAddress(), pkt->getDataIOVirtualAddress(),
                                dataOffset, len, kTxBufferSize, data)) {
            iv->txBadLen++;
            txRejectPacket(iv, pkt, qidx);
            rejected = true;
            accepted++;
            continue;
        }
        uint8_t *frame = data.frame;
        uint64_t iova = data.iova;

        if (iv->oddLogged < 12) {
            const uint8_t *va = len >= 18 ? frame : nullptr;
            uint16_t et = (len >= 14 && va) ? (uint16_t)(va[12] << 8 | va[13]) : 0;
            if (len < 54 || (et != 0x0800 && et != 0x86DD && et != 0x0806)) {
                iv->oddLogged++;
                Log("tx odd pkt: q %u len %u dataoff %zu svc 0x%x ethertype 0x%04x head %02x%02x%02x%02x%02x%02x %02x%02x%02x%02x%02x%02x %02x%02x %02x%02x%02x%02x",
                    qidx, len, dataOffset, pkt->getServiceClass(), et,
                    va?va[0]:0, va?va[1]:0, va?va[2]:0, va?va[3]:0, va?va[4]:0, va?va[5]:0,
                    va?va[6]:0, va?va[7]:0, va?va[8]:0, va?va[9]:0, va?va[10]:0, va?va[11]:0,
                    va?va[12]:0, va?va[13]:0, va?va[14]:0, va?va[15]:0, va?va[16]:0, va?va[17]:0);
            }
        }
        /*
         * A packet can go out as one frame if it fits both the local MTU
         * and the requested TCP segment size. Check the requested MSS before
         * clamping it to the hardware limit, so a single jumbo segment stays whole.
         */
        uint16_t mss = 0;
        IOUserNetworkPacketTSOFlags tso = 0;
        pkt->getTSOInfo(&mss, &tso);

        const uint32_t mtu = hw->mtu;
        bool tso4 = (tso & kIOUserNetworkPacketTSOIPV4) != 0;
        if (iv->tsoEnabled && (tso4 || (tso & kIOUserNetworkPacketTSOIPV6)) &&
            (len - kMacHdrLen > mtu || tsoPayloadExceedsMSS(frame, len, mss, tso4))) {
            if (mss > MSS_MAX) {
                RTL8127TsoPlan plan;
                if (!rtl8127PlanSoftwareTso(frame, len, mtu, mss, tso4, plan) ||
                    plan.segmentCount > (kNumTxDesc - 2) / 2) {
                    iv->txSoftwareTsoInvalid++;
                    txRejectPacket(iv, pkt, qidx);
                    rejected = true;
                    accepted++;
                    continue;
                }

                // Reserve the entire batch or leave the original packet queued for retry.
                const uint32_t bytes = plan.payloadLength + plan.segmentCount * plan.headerLength;
                if ((uint32_t)freeDesc < plan.segmentCount * 2 + 2 ||
                    inflightBytes + bytes > (SInt64)kTxInflightBytesLimit) {
                    iv->txNoSpaceCalls++;
                    iv->txNoSpacePackets += packetCount - i;
                    break;
                }
                txSubmitSoftwareTso(iv, pkt, qidx, data, plan, bytes);
                accepted++;
                continue;
            }

            uint32_t tcpOff;
            const uint32_t segsz = mss ? mss : MSS_MAX;

            if (tso4) {
                tcpOff = prepareTSO4(frame);
                cmd = (GiantSendv4 | (tcpOff << GTTCPHO_SHIFT));
            } else {
                tcpOff = prepareTSO6(frame);
                cmd = (GiantSendv6 | (tcpOff << GTTCPHO_SHIFT));
            }
            opts2 = ((segsz & MSSMask) << MSSShift_8125);
        } else {
            /* Checksum offload, same opts2 bits as the kext outputStart(). */
            IOUserNetworkPacketTxChecksumFlags csum = 0;
            uint16_t start = 0, stuff = 0;
            pkt->getTxChecksumInfo(&csum, &start, &stuff);

            if (csum & kIOUserNetworkPacketTxCsumPartial) {
                iv->txPartial++;
                if (!txPartialChecksum(frame, len, start, stuff, &opts2))
                    iv->txPartialFail++;
            } else if ((csum & kIOUserNetworkPacketTxCsumTCPIPV4) || (tso & kIOUserNetworkPacketTSOIPV4))
                opts2 = (TxIPCS_C | TxTCPCS_C);
            else if (csum & kIOUserNetworkPacketTxCsumUDPIPV4)
                opts2 = (TxIPCS_C | TxUDPCS_C);
            else if ((csum & kIOUserNetworkPacketTxCsumTCPIPV6) || (tso & kIOUserNetworkPacketTSOIPV6))
                opts2 = (TxTCPCS_C | TxIPV6F_C | ((kMacHdrLen + kIPv6HdrLen) << TCPHO_SHIFT));
            else if (csum & kIOUserNetworkPacketTxCsumUDPIPV6)
                opts2 = (TxUDPCS_C | TxIPV6F_C | ((kMacHdrLen + kIPv6HdrLen) << TCPHO_SHIFT));
            else if (csum & kIOUserNetworkPacketTxCsumIPHdr)
                opts2 = TxIPCS_C;
        }

        index = hw->txNextDescIndex;
        opts1 = ((len & kTxDescLenMask) | cmd | FirstFrag | LastFrag);

        iv->txPkt[index] = pkt;
        iv->txPktQueue[index] = (uint8_t)qidx;
        iv->txPktLen[index] = len;
        __atomic_fetch_add(&iv->txInflightBytes, (SInt64)len, __ATOMIC_ACQ_REL);
        txWriteDescriptor(iv, index, iova, opts1 | DescOwn, opts2);

        iv->txSubmitted++;
        iv->txBytes += len;
        if (cmd) iv->txTso++;
        if (iv->txSynLogged < 100) {
            char d[96];
            if (describeTcpSyn(frame, len, d, sizeof(d))) {
                iv->txSynLogged++;
                uint32_t tf = pkt->getTxCsumFlags();
                IOUserNetworkPacketTxChecksumFlags cf = 0; uint16_t cs = 0, cst = 0;
                pkt->getTxChecksumInfo(&cf, &cs, &cst);
                Log("tx SYN %{public}s csumflags 0x%x info 0x%x start %u stuff %u tso 0x%x/%u opts2 0x%08x cmd 0x%08x dataoff %zu",
                    d, tf, cf, cs, cst, tso, mss, opts2, cmd, dataOffset);
            }
        }

        if (iv->txDebugLogged < 4) {
            iv->txDebugLogged++;
            Log("tx#%llu idx %u len %u opts1 0x%08x opts2 0x%08x iova 0x%llx tail %u",
                iv->txSubmitted, index, len, opts1 | DescOwn | (index == kTxLastDesc ? RingEnd : 0),
                opts2, iova, hw->txTailPtr0 + 1);
        }

        hw->txNextDescIndex = (index + 1) & kTxDescMask;
        hw->txTailPtr0++;
        OSAddAtomic(-1, &hw->txNumFreeDesc);
        accepted++;
    }

    if (iv->txSubmitted != submittedBefore)
        iv->txNonemptyCalls++;
    if (accepted) {
        /* Order descriptor stores before the doorbell MMIO write. */
        wmb();
        hw->rtl812xDoorbell(tp, hw->txTailPtr0);
    }
    IOLockUnlock(iv->txLock);
    if (rejected)
        iv->txCompQueues[qidx]->requestEnqueue();
    return accepted;
}

static uint32_t txQueryFreeSpace(OSObject *target,
                                 IOUserNetworkPacketQueue *queue,
                                 uint32_t *freeSpaceBytes)
{
    RTL8127Driver *driver = (RTL8127Driver *)target;
    RTL8127Driver_IVars *iv = driver->ivars;
    RTL8127Hw *hw = iv->hw;
    SInt32 freeDesc = __atomic_load_n(&hw->txNumFreeDesc, __ATOMIC_ACQUIRE);
    SInt64 inflightBytes = __atomic_load_n(&iv->txInflightBytes, __ATOMIC_ACQUIRE);
    SInt64 availBytes = (SInt64)kTxInflightBytesLimit - inflightBytes;

    if (freeDesc < 0)
        freeDesc = 0;
    if (availBytes <= 0 || freeDesc == 0) {
        if (freeSpaceBytes)
            *freeSpaceBytes = 0;
        return 0;
    }
    if (freeSpaceBytes)
        *freeSpaceBytes = (uint32_t)(availBytes > (SInt64)UINT32_MAX ? UINT32_MAX : availBytes);
    return (uint32_t)freeDesc;
}

/* TX completion: the framework collects packets we have transmitted. */
static uint32_t txEnqueueAction(OSObject *target,
                                IOUserNetworkPacketQueue *queue,
                                IOUserNetworkPacket *packets[],
                                uint32_t arrayCapacity,
                                void *refCon)
{
    RTL8127Driver *driver = (RTL8127Driver *)target;
    RTL8127Driver_IVars *iv = driver->ivars;
    uint32_t count = 0;
    uint32_t qidx = txQueueIndex(iv, queue);

    while (count < arrayCapacity) {
        IOUserNetworkPacket *pkt = fifoPop(&iv->txDoneFifo[qidx]);
        if (!pkt)
            pkt = fifoPop(&iv->txRejectedFifo[qidx]);
        if (!pkt)
            break;
        packets[count++] = pkt;
    }
    __atomic_fetch_add(&iv->txCompletionCalls[qidx], 1ULL, __ATOMIC_RELAXED);
    __atomic_fetch_add(&iv->txCompletionPackets[qidx], (uint64_t)count, __ATOMIC_RELAXED);
    return count;
}

/* RX submission: the framework hands us empty packets for the RX ring. */
static uint32_t rxDequeueAction(OSObject *target,
                                IOUserNetworkPacketQueue *queue,
                                IOUserNetworkPacket **packets,
                                uint32_t packetCount,
                                void *refCon)
{
    RTL8127Driver *driver = (RTL8127Driver *)target;
    RTL8127Driver_IVars *iv = driver->ivars;
    uint32_t accepted = 0;

    while (accepted < packetCount) {
        if (!fifoPush(&iv->rxFreeFifo, packets[accepted]))
            break;
        accepted++;
    }
    return accepted;
}

/* RX completion: the framework collects packets we have received. */
static uint32_t rxEnqueueAction(OSObject *target,
                                IOUserNetworkPacketQueue *queue,
                                IOUserNetworkPacket *packets[],
                                uint32_t arrayCapacity,
                                void *refCon)
{
    RTL8127Driver *driver = (RTL8127Driver *)target;
    RTL8127Driver_IVars *iv = driver->ivars;
    uint32_t count = 0;

    while (count < arrayCapacity) {
        IOUserNetworkPacket *pkt = fifoPop(&iv->rxDoneFifo);
        if (!pkt)
            break;
        packets[count++] = pkt;
    }
    return count;
}

#pragma mark - ring management (work queue context)

static bool rxRingRefill(RTL8127Driver_IVars *iv)
{
    bool complete = true;

    for (uint32_t i = 0; i < kNumRxDesc; i++) {
        uint64_t word1;

        if (iv->rxPkt[i])
            continue;

        IOUserNetworkPacket *pkt = fifoPop(&iv->rxFreeFifo);
        if (!pkt && iv->rxPool) {
            if (iv->rxPool->allocatePacket(&pkt) != kIOReturnSuccess)
                pkt = nullptr;
        }
        if (!pkt) {
            complete = false;
            break;
        }
        pkt->prepareWithQueue(iv->rxSubQueue, kIOUserNetworkPacketDirectionRx);
        iv->rxPkt[i] = pkt;

        word1 = (kRxBufferSize | DescOwn);
        if (i == kRxLastDesc)
            word1 |= RingEnd;

        iv->rxRing[i].addr = OSSwapHostToLittleInt64(pkt->getDataIOVirtualAddress());
        iv->rxRing[i].opts2 = 0;
        iv->rxRing[i].opts1 = OSSwapHostToLittleInt32((uint32_t)word1);
    }
    wmb();
    return complete;
}

/*
 * Re-arm the whole rx ring and restart at descriptor 0. Required after any
 * chip reset: rtl812xLinkDownPatch() -> rtl8125_hw_reset() soft-resets the
 * NIC on every link drop, which moves its rx pointer back to the ring base
 * while the buffers stay where they were. The kext does this in
 * clearRxTxRings(); without it the chip and the driver end up waiting on
 * each other (chip on a filled, un-rearmed descriptor, driver on an armed
 * one the chip will never reach) with an RxDescUnavail interrupt storm and
 * no packet delivered until the card is replugged.
 */
static void rxRingRearm(RTL8127Driver_IVars *iv)
{
    for (uint32_t i = 0; i < kNumRxDesc; i++) {
        uint64_t word1;

        if (!iv->rxPkt[i])
            continue;
        word1 = (kRxBufferSize | DescOwn);
        if (i == kRxLastDesc)
            word1 |= RingEnd;
        iv->rxRing[i].opts2 = 0;
        iv->rxRing[i].opts1 = OSSwapHostToLittleInt32((uint32_t)word1);
    }
    iv->hw->rxNextDescIndex = 0;
    wmb();
    rxRingRefill(iv);
}

static void txRingReclaim(RTL8127Driver *driver, bool abort)
{
    RTL8127Driver_IVars *iv = driver->ivars;
    RTL8127Hw *hw = iv->hw;
    struct rtl8125_private *tp = &hw->linuxData;
    uint32_t nextClose = abort ? hw->txTailPtr0 : hw->rtl812xGetHwCloPtr(tp);
    uint32_t numDone = (nextClose - hw->txClosePtr0) & tp->MaxTxDescPtrMask;
    const uint32_t reclaimed = numDone;
    bool didWork[kNumTxQueues] = {};
    bool any = false;

    if (!abort) {
        iv->txReclaimCalls++;
        iv->txReclaimedDescriptors += reclaimed;
        if (reclaimed > iv->txReclaimMaxBatch)
            iv->txReclaimMaxBatch = reclaimed;
    }
    hw->txClosePtr0 = nextClose;

    while (numDone-- > 0) {
        uint32_t index = hw->txDirtyDescIndex;
        IOUserNetworkPacket *pkt = iv->txPkt[index];
        uint32_t qidx = iv->txPktQueue[index] < kNumTxQueues ? iv->txPktQueue[index] : 0;

        iv->txPkt[index] = nullptr;
        if (pkt) {
            __atomic_fetch_sub(&iv->txInflightBytes, (SInt64)iv->txPktLen[index], __ATOMIC_ACQ_REL);
            pkt->setCompletionStatus(abort ? kIOReturnAborted : kIOReturnSuccess);
            iv->txCompleted++;
            didWork[qidx] = true;
            any = true;
            if (!fifoPush(&iv->txDoneFifo[qidx], pkt)) {
                iv->txDroppedFifo++;
                if (!iv->txDropWarned) {
                    iv->txDropWarned = true;
                    Log("tx completion FIFO full - dropping completions (framework thread behind)");
                }
                iv->txPool->deallocatePacket(pkt);
            }
        }
        hw->txDirtyDescIndex = (index + 1) & kTxDescMask;
    }
    /* Publish all freed slots before notifying queues; retain seq_cst ordering. */
    if (reclaimed) {
        if (!abort)
            iv->txReclaimNonempty++;
        OSAddAtomic((SInt32)reclaimed, &hw->txNumFreeDesc);
    }
    if (any) {
        for (uint32_t i = 0; i < kNumTxQueues; i++) {
            if (didWork[i] && !abort) {
                int32_t depth = fifoSampleDepth(&iv->txDoneFifo[i]);
                if (depth >= 0 && (uint32_t)depth > iv->txDoneSampledMax[i])
                    iv->txDoneSampledMax[i] = (uint32_t)depth;
            }
            if (didWork[i] && iv->txCompQueues[i])
                iv->txCompQueues[i]->requestEnqueue();
            if (iv->txSubQueues[i])
                iv->txSubQueues[i]->requestDequeue();
        }
    }
}

static void rxRingService(RTL8127Driver *driver)
{
    RTL8127Driver_IVars *iv = driver->ivars;
    RTL8127Hw *hw = iv->hw;
    bool delivered = false;

    for (uint32_t budget = 0; budget < kNumRxDesc; budget++) {
        uint32_t index = hw->rxNextDescIndex;
        volatile RtlDextRxDesc *desc = &iv->rxRing[index];
        uint32_t status = OSSwapLittleToHostInt32(desc->opts1);
        IOUserNetworkPacket *pkt;
        int32_t length;

        if (status & DescOwn)
            break;

        pkt = iv->rxPkt[index];
        if (!pkt)
            break;

        length = (int32_t)(status & 0x3fff) - 4 /* FCS */;

        if ((status & RxRES) || length <= 0 ||
            !(status & FirstFrag) || !(status & LastFrag)) {
            /* Error or fragmented jumbo: recycle the buffer in place. */
            iv->rxErrors++;
            uint64_t word1 = (kRxBufferSize | DescOwn);
            if (index == kRxLastDesc)
                word1 |= RingEnd;
            wmb();
            desc->opts1 = OSSwapHostToLittleInt32((uint32_t)word1);
        } else {
            uint32_t opts2 = OSSwapLittleToHostInt32(desc->opts2);

            iv->rxPkt[index] = nullptr;
            pkt->setDataLength((uint32_t)length);

            /* RX checksum offload result, same bits as the kext. */
            IOUserNetworkPacketRxChecksumFlags csum = 0;
            if (opts2 & RxV4F) {
                csum |= kIOUserNetworkPacketRxCsumIPChecked;
                if (!(opts2 & RxIPF))
                    csum |= kIOUserNetworkPacketRxCsumIPValid;
            }
            if (((opts2 & RxTCPT) && !(opts2 & RxTCPF)) ||
                ((opts2 & RxUDPT) && !(opts2 & RxUDPF)))
                csum |= (kIOUserNetworkPacketRxCsumDataValid | kIOUserNetworkPacketRxCsumPseudoHdr);
            if (csum)
                pkt->setRxChecksumInfo(csum, 0xffff);

            iv->rxDelivered++;
            if (iv->rxSynLogged < 100) {
                char d[96];
                if (describeTcpSyn((const uint8_t *)pkt->getDataVirtualAddress(), (uint32_t)length, d, sizeof(d))) {
                    iv->rxSynLogged++;
                    Log("rx SYN %{public}s opts2 0x%08x", d, opts2);
                }
            }

            if (!fifoPush(&iv->rxDoneFifo, pkt)) {
                iv->rxDroppedFifo++;
                if (!iv->rxDropWarned) {
                    iv->rxDropWarned = true;
                    Log("rx FIFO full - dropping packets (framework thread behind)");
                }
                iv->rxPool->deallocatePacket(pkt);
            }
            delivered = true;
        }
        hw->rxNextDescIndex = (index + 1) & kRxDescMask;
    }

    if (!rxRingRefill(iv))
        iv->rxRefillShort++;

    if (delivered && iv->rxCompQueue) {
        iv->rxCompQueue->requestEnqueue();
        if (iv->rxSubQueue)
            iv->rxSubQueue->requestDequeue();
    }
}

#pragma mark - link management (work queue context)

static void updateLinkStatus(RTL8127Driver *driver, bool reportInitialState = false)
{
    RTL8127Driver_IVars *iv = driver->ivars;
    RTL8127Hw *hw = iv->hw;
    struct rtl8125_private *tp = &hw->linuxData;
    UInt32 status = RTL_R32(tp, PHYstatus);

    if ((status != 0xffffffff) && (status & RtlHwLinkStatus)) {
        uint32_t media;

        if (status & _10000bpsF)
            media = iv->fiberMode ? kIOUserNetworkMediaEthernet10GBaseSR
                                  : kIOUserNetworkMediaEthernet10GBaseT;
        else if (status & (_5000bpsF | _10000bpsL))
            media = kIOUserNetworkMediaEthernet5000BaseT;
        else if (status & (_2500bpsF | _5000bpsL))
            media = kIOUserNetworkMediaEthernet2500BaseT;
        else if (status & (_1000bpsF | _2500bpsL | _1000bpsL))
            media = iv->fiberMode ? kIOUserNetworkMediaEthernet1000BaseSX
                                  : kIOUserNetworkMediaEthernet1000BaseT;
        else if (status & _100bps)
            media = kIOUserNetworkMediaEthernet100BaseTX;
        else
            media = kIOUserNetworkMediaEthernet10BaseT;

        /* The media constants carry no duplex option; report it from PHYstatus. */
        media |= (status & FullDup) ? kIOUserNetworkMediaOptionFullDuplex
                                    : kIOUserNetworkMediaOptionHalfDuplex;

        hw->rtl812xLinkOnPatch(tp);

        /* Restart the datapath. */
        RTL_W8(tp, ChipCmd, CmdTxEnb | CmdRxEnb);
        set_bit(__LINK_UP, &hw->stateFlags);

        if (!iv->linkUp || media != iv->currentMedia) {
            iv->linkUp = true;
            iv->currentMedia = media;
            IOReturn linkRet = driver->reportLinkStatus(kIOUserNetworkLinkStatusActive, media);
            Log("link up, PHYstatus 0x%08x media 0x%08x reportLinkStatus 0x%x", status, media, linkRet);

            /* Packets refused while the link was down are still queued in
             * the framework: ask for them now, and for fresh rx buffers. */
            for (uint32_t i = 0; i < kNumTxQueues; i++)
                if (iv->txSubQueues[i])
                    iv->txSubQueues[i]->requestDequeue();
            if (iv->rxSubQueue)
                iv->rxSubQueue->requestDequeue();
        }
    } else if (iv->linkUp) {
        /*
         * Confirm before tearing the datapath down: a transient PHYstatus
         * read during a noisy moment must not trigger the full chip reset
         * below, which itself costs a 1-2 s outage. r8127 defers its link
         * check by a few jiffies for the same reason.
         */
        IOSleep(20);
        status = RTL_R32(tp, PHYstatus);
        if ((status != 0xffffffff) && (status & RtlHwLinkStatus)) {
            iv->linkGlitches++;
            Log("link glitch ignored (PHYstatus back up after 20 ms, %llu so far)", iv->linkGlitches);
            return;
        }

        iv->linkUp = false;
        clear_bit(__LINK_UP, &hw->stateFlags);

        /*
         * Exclude the TX producer (framework thread, holds txLock while it
         * writes descriptors and rings the doorbell) for the whole reset
         * and ring restart; linkUp = false alone does not stop a batch
         * already in progress.
         */
        IOLockLock(iv->txLock);
        hw->rtl812xLinkDownPatch(tp);

        /* The chip was just soft-reset: return all in-flight tx packets
         * and restart both rings at descriptor 0, like the kext. */
        txRingReclaim(driver, true);
        hw->txTailPtr0 = hw->txClosePtr0 = 0;
        hw->txNextDescIndex = hw->txDirtyDescIndex = 0;
        hw->txNumFreeDesc = kNumTxDesc;
        __atomic_store_n(&iv->txInflightBytes, (SInt64)0, __ATOMIC_RELEASE);
        rxRingRearm(iv);
        IOLockUnlock(iv->txLock);

        IOReturn linkRet = driver->reportLinkStatus(kIOUserNetworkLinkStatusInactive, iv->currentMedia);
        Log("link down, reportLinkStatus 0x%x", linkRet);

        hw->rtl812xSetPhyMedium(tp, tp->autoneg, tp->speed, tp->duplex, tp->advertising);
    } else if (reportInitialState) {
        /* Publish the initial inactive state even if no link change occurs. */
        IOReturn linkRet = driver->reportLinkStatus(kIOUserNetworkLinkStatusInactive, iv->currentMedia);
        Log("initial link down, PHYstatus 0x%08x reportLinkStatus 0x%x", status, linkRet);
    }
}

#pragma mark - interrupt

void IMPL(RTL8127Driver, InterruptOccurred)
{
    RTL8127Driver_IVars *iv = ivars;
    RTL8127Hw *hw = iv->hw;
    struct rtl8125_private *tp = &hw->linuxData;
    UInt32 status = RTL_R32(tp, ISR0_8125);

    if ((status == 0xFFFFFFFF) || !status)
        return;

    /* Mask, then ack (same order as the kext). */
    RTL_W32(tp, IMR0_8125, 0x0000);
    RTL_W32(tp, ISR0_8125, (status & ~RxFIFOOver));

    iv->isrCount++;
    iv->lastIsrStatus = status;
    if (status & (RxOK | RxDescUnavail)) iv->isrRx++;
    if (status & TxOK) iv->isrTx++;
    if (status & PCSTimeout) iv->isrTimer++;
    if (status & LinkChg) iv->isrLink++;

    if (iv->interfaceEnabled) {
        if (status & (RxOK | RxDescUnavail))
            rxRingService(this);

        if (status & (TxOK | RxOK | PCSTimeout))
            txRingReclaim(this, false);

        /*
         * Interrupt mitigation, as validated in the kext at line rate:
         * after a burst, stop taking TxOK interrupts and let a chip timer
         * (PCSTimeout) sweep the completions instead; RxOK stays armed.
         */
        if (status & (TxOK | RxOK)) {
            RTL_W32(tp, TIMER_INT0_8125, 0x5000);
            RTL_W32(tp, TCTR0_8125, 0x5000);
            hw->intrMask = hw->intrMaskTimer;
        } else if (status & PCSTimeout) {
            RTL_W32(tp, TIMER_INT0_8125, 0x0000);
            hw->intrMask = hw->intrMaskRxTx;
        }
    }

    /*
     * Link changes are handled only once the interface is enabled:
     * setInterfaceEnable() runs on a framework thread and reprograms the
     * PHY/SerDes through OCP transactions; a LinkChg handled here at the
     * same time would interleave its own OCP accesses with them.
     */
    if ((status & LinkChg) && iv->interfaceEnabled) {
        updateLinkStatus(this);
        RTL_W32(tp, TIMER_INT0_8125, 0x0000);
        hw->intrMask = hw->intrMaskRxTx;
    }

    RTL_W32(tp, IMR0_8125, hw->intrMask);
}

void IMPL(RTL8127Driver, StatsTimerOccurred)
{
    RTL8127Driver_IVars *iv = ivars;
    RTL8127Hw *hw = iv->hw;
    struct rtl8125_private *tp = &hw->linuxData;

    if (iv->interfaceEnabled) {
        /*
         * Rx stall safety net: thousands of rx interrupts in 5 s without a
         * single delivered packet means the chip is stuck on a descriptor
         * we are not looking at (see rxRingRearm). Re-arm and restart rx
         * rather than waiting for a replug.
         */
        uint64_t isrDelta = iv->isrRx - iv->rxStallIsrSample;
        if (iv->linkUp && isrDelta > 5000 && iv->rxDelivered == iv->rxStallDeliveredSample) {
            iv->rxStallRecoveries++;
            Log("rx stall: %llu rx interrupts, no packet delivered, rx next %u opts1 0x%08x - re-arming the rx ring (recovery %llu)",
                isrDelta, hw->rxNextDescIndex,
                OSSwapLittleToHostInt32(iv->rxRing[hw->rxNextDescIndex].opts1), iv->rxStallRecoveries);
            RTL_W8(tp, ChipCmd, CmdTxEnb);
            rxRingRearm(iv);
            RTL_W8(tp, ChipCmd, CmdTxEnb | CmdRxEnb);
            if (iv->rxSubQueue)
                iv->rxSubQueue->requestDequeue();
        }
        iv->rxStallIsrSample = iv->isrRx;
        iv->rxStallDeliveredSample = iv->rxDelivered;

        /* Chip tally counters: the dump issued at the previous tick has
         * landed when the CounterDump bit reads back clear. */
        if (iv->tallyPending && !(RTL_R32(tp, CounterAddrLow) & CounterDump) && iv->statData) {
            volatile RtlStatData *st = iv->statData;
            Log("tally: tx pkts %llu err %llu underrun %u | rx pkts %llu err %u missed %u macmissed-runt %u uni %llu bcast %llu mcast %u | octets tx %llu rx %llu",
                (uint64_t)OSSwapLittleToHostInt64(st->txPackets), (uint64_t)OSSwapLittleToHostInt64(st->txErrors),
                OSSwapLittleToHostInt16(st->txUnderun),
                (uint64_t)OSSwapLittleToHostInt64(st->rxPackets), OSSwapLittleToHostInt32(st->rxErrors),
                OSSwapLittleToHostInt16(st->rxMissed), OSSwapLittleToHostInt32(st->rxRunt),
                (uint64_t)OSSwapLittleToHostInt64(st->rxUnicast), (uint64_t)OSSwapLittleToHostInt64(st->rxBroadcast),
                OSSwapLittleToHostInt32(st->rxMulticast),
                (uint64_t)OSSwapLittleToHostInt64(st->txOctets), (uint64_t)OSSwapLittleToHostInt64(st->rxOctets));
            /* Error breakdown: which kind of bad frame the MAC is counting.
             * alignErrors/rxFrame2Long/rxRunt/rxMacError/unknown-opcode are
             * the extended tally fields; rdu/tdu are descriptor-unavailable
             * events. */
            Log("tally-err: align %u toolong %u runt %u macerr %u unkop %u pause %u tcamdrop %u rdu %u tdu %u",
                OSSwapLittleToHostInt32(st->alignErrors32), OSSwapLittleToHostInt32(st->rxFrame2Long),
                OSSwapLittleToHostInt32(st->rxRunt), OSSwapLittleToHostInt32(st->rxMacError),
                OSSwapLittleToHostInt32(st->rxUnknownOpcode), OSSwapLittleToHostInt32(st->rxPauseAll),
                OSSwapLittleToHostInt32(st->rxTcamDropped), OSSwapLittleToHostInt32(st->rdu),
                OSSwapLittleToHostInt32(st->tdu));
            iv->tallyPending = false;
        }
        if (!iv->tallyPending) {
            uint32_t cmd = (uint32_t)(hw->statPhyAddr & 0xffffffffULL);
            RTL_W32(tp, CounterAddrHigh, (uint32_t)(hw->statPhyAddr >> 32));
            RTL_W32(tp, CounterAddrLow, cmd);
            RTL_W32(tp, CounterAddrLow, cmd | CounterDump);
            iv->tallyPending = true;
        }

        {
            uint32_t ri = hw->rxNextDescIndex;
            Log("regs: ChipCmd 0x%02x RxConfig 0x%08x TxConfig 0x%08x RxMaxSize %u RxDesc 0x%08x%08x (ring 0x%llx) TxDesc 0x%08x%08x (ring 0x%llx) | rx next %u opts1 0x%08x addr 0x%llx rxPkt %{public}s",
                RTL_R8(tp, ChipCmd), RTL_R32(tp, RxConfig), RTL_R32(tp, TxConfig), RTL_R16(tp, RxMaxSize),
                RTL_R32(tp, RxDescAddrHigh), RTL_R32(tp, RxDescAddrLow), hw->rxPhyAddr,
                RTL_R32(tp, TxDescStartAddrHigh), RTL_R32(tp, TxDescStartAddrLow), hw->txPhyAddr,
                ri, OSSwapLittleToHostInt32(iv->rxRing[ri].opts1), (uint64_t)OSSwapLittleToHostInt64(iv->rxRing[ri].addr),
                iv->rxPkt[ri] ? "set" : "NULL");
        }

        struct {
            uint64_t calls[kNumTxQueues], packets[kNumTxQueues], badLen, nonempty;
            uint64_t noLinkCalls, noLinkPackets, noSpaceCalls, noSpacePackets, offset;
            uint64_t submitted, bytes, tso, softwareTso, softwareTsoFrames, softwareTsoInvalid;
        } txq;
        IOLockLock(iv->txLock);
        memcpy(txq.calls, iv->txDequeueCalls, sizeof(txq.calls));
        memcpy(txq.packets, iv->txPerQueue, sizeof(txq.packets));
        txq.badLen = iv->txBadLen; txq.nonempty = iv->txNonemptyCalls;
        txq.noLinkCalls = iv->txNoLinkCalls; txq.noLinkPackets = iv->txNoLinkPackets;
        txq.noSpaceCalls = iv->txNoSpaceCalls; txq.noSpacePackets = iv->txNoSpacePackets;
        txq.offset = iv->txNonzeroDataOffset;
        txq.submitted = iv->txSubmitted; txq.bytes = iv->txBytes; txq.tso = iv->txTso;
        txq.softwareTso = iv->txSoftwareTso;
        txq.softwareTsoFrames = iv->txSoftwareTsoFrames;
        txq.softwareTsoInvalid = iv->txSoftwareTsoInvalid;
        IOLockUnlock(iv->txLock);
        Log("txq: calls %llu/%llu/%llu/%llu pkts %llu/%llu/%llu/%llu badlen %llu nonempty %llu | refused link calls %llu pkts %llu space calls %llu pkts %llu | offered offset-nonzero %llu",
            txq.calls[0], txq.calls[1], txq.calls[2], txq.calls[3],
            txq.packets[0], txq.packets[1], txq.packets[2], txq.packets[3], txq.badLen, txq.nonempty,
            txq.noLinkCalls, txq.noLinkPackets, txq.noSpaceCalls, txq.noSpacePackets, txq.offset);
        Log("tx software TSO: batches %llu frames %llu invalid %llu",
            txq.softwareTso, txq.softwareTsoFrames, txq.softwareTsoInvalid);
        uint64_t completionCalls[kNumTxQueues], completionPackets[kNumTxQueues];
        int32_t depths[kNumTxQueues];
        for (uint32_t i = 0; i < kNumTxQueues; i++) {
            completionCalls[i] = __atomic_load_n(&iv->txCompletionCalls[i], __ATOMIC_RELAXED);
            completionPackets[i] = __atomic_load_n(&iv->txCompletionPackets[i], __ATOMIC_RELAXED);
            depths[i] = fifoSampleDepth(&iv->txDoneFifo[i]);
            if (depths[i] >= 0 && (uint32_t)depths[i] > iv->txDoneSampledMax[i])
                iv->txDoneSampledMax[i] = (uint32_t)depths[i];
        }
        Log("tx completion: calls %llu/%llu/%llu/%llu returned %llu/%llu/%llu/%llu | reclaim calls %llu nonempty %llu desc %llu maxbatch %u | fifo sampled depth %d/%d/%d/%d max %u/%u/%u/%u",
            completionCalls[0], completionCalls[1], completionCalls[2], completionCalls[3],
            completionPackets[0], completionPackets[1], completionPackets[2], completionPackets[3],
            iv->txReclaimCalls, iv->txReclaimNonempty, iv->txReclaimedDescriptors, iv->txReclaimMaxBatch,
            depths[0], depths[1], depths[2], depths[3],
            iv->txDoneSampledMax[0], iv->txDoneSampledMax[1], iv->txDoneSampledMax[2], iv->txDoneSampledMax[3]);
        /* Die temperature, same sensor and conversion as r8127's
         * /proc/net/r8127/<if>/temp (PHY OCP 0xBD84, 10 bits, 0.5 C/LSB,
         * two's complement above 512). Logged raw too in case the copper
         * PHY block answers nonsense in fiber mode. */
        uint16_t tsRaw = mdio_direct_read_phy_ocp(tp, 0xBD84) & 0x3ff;
        int tempC = (tsRaw <= 512) ? (int)(tsRaw / 2) : -(int)((512 - (tsRaw - 512)) / 2);
        Log("stats: link %u temp %dC (raw 0x%03x) tx sub %llu done %llu tso %llu partial %llu/%llu bytes %llu free %d tail %u close %u hwclo %u | rx deliv %llu err %llu short %llu | isr %llu rx %llu tx %llu tmr %llu link %llu last 0x%08x imr 0x%08x | fifo drops tx %llu rx %llu",
            iv->linkUp, tempC, tsRaw, txq.submitted, iv->txCompleted, txq.tso, iv->txPartial, iv->txPartialFail, txq.bytes,
            __atomic_load_n(&hw->txNumFreeDesc, __ATOMIC_ACQUIRE), hw->txTailPtr0, hw->txClosePtr0,
            hw->rtl812xGetHwCloPtr(tp),
            iv->rxDelivered, iv->rxErrors, iv->rxRefillShort,
            iv->isrCount, iv->isrRx, iv->isrTx, iv->isrTimer, iv->isrLink, iv->lastIsrStatus,
            RTL_R32(tp, IMR0_8125), iv->txDroppedFifo, iv->rxDroppedFifo);
    }
    if (iv->statsTimer)
        iv->statsTimer->WakeAtTime(kIOTimerClockMonotonicRaw, time + 5ULL * 1000000000ULL, 0);
}

#pragma mark - Start / Stop

kern_return_t IMPL(RTL8127Driver, Start)
{
    kern_return_t ret;
    uint32_t txConfig = 0;
    uint16_t fiberReg;
    uint16_t cmd;
    uint64_t barVirt = 0;
    uint64_t iova = 0;
    void *virt = nullptr;
    RTL8127Hw *hw = ivars->hw;
    struct rtl8125_private *tp = &hw->linuxData;
    int bar;

    ret = Start(provider, SUPERDISPATCH);
    if (ret != kIOReturnSuccess) {
        Log("super::Start failed: 0x%x", ret);
        return ret;
    }

    ivars->pciDevice = OSDynamicCast(IOPCIDevice, provider);
    if (!ivars->pciDevice) {
        Log("provider is not an IOPCIDevice");
        goto fail;
    }

    ret = ivars->pciDevice->Open(this, 0);
    if (ret != kIOReturnSuccess) {
        Log("failed to open PCI device: 0x%x", ret);
        goto fail;
    }
    ivars->opened = true;

    ivars->cfg.dev = ivars->pciDevice;
    ivars->cfg.owner = this;
    hw->pciDevice = &ivars->cfg;

    /* Enable memory space and bus mastering. */
    ivars->pciDevice->ConfigurationRead16(kIOPCIConfigurationOffsetCommand, &cmd);
    cmd |= (kIOPCICommandBusMaster | kIOPCICommandMemorySpace);
    ivars->pciDevice->ConfigurationWrite16(kIOPCIConfigurationOffsetCommand, cmd);

    hw->pciDeviceData.vendor = ivars->cfg.extendedConfigRead16(kIOPCIConfigurationOffsetVendorID);
    hw->pciDeviceData.device = ivars->cfg.extendedConfigRead16(kIOPCIConfigurationOffsetDeviceID);
    hw->pciDeviceData.subsystem_vendor = ivars->cfg.extendedConfigRead16(kIOPCIConfigurationOffsetSubSystemVendorID);
    hw->pciDeviceData.subsystem_device = ivars->cfg.extendedConfigRead16(kIOPCIConfigurationOffsetSubSystemID);

    /* Locate the PCIe capability for the ASPM setup. */
    {
        uint8_t capPtr = ivars->cfg.extendedConfigRead8(kIOPCIConfigurationOffsetCapabilitiesPtr);
        int guard = 0;

        while (capPtr && guard++ < 16) {
            uint8_t capId = ivars->cfg.extendedConfigRead8(capPtr);
            if (capId == 0x10) {        /* PCI Express capability */
                hw->pcieCapOffset = capPtr;
                break;
            }
            capPtr = ivars->cfg.extendedConfigRead8(capPtr + 1);
        }
    }

    /*
     * Locate the MMIO BAR, then map it into this process: the ported
     * hardware layer accesses registers through tp->mmio_addr. We don't
     * pin a specific chip signature here (this dext is generic across the
     * RTL812x family) -- any BAR that reads back a plausible TxConfig is
     * accepted, and rtl812xIdentifyChip() decides the exact chip below.
     */
    ivars->barIndex = 0xFF;
    for (bar = 0; bar < 6; bar++) {
        txConfig = 0;
        ivars->pciDevice->MemoryRead32((uint8_t)bar, 0x40 /* TxConfig */, &txConfig);
        if (txConfig != 0 && txConfig != 0xFFFFFFFF) {
            ivars->barIndex = (uint8_t)bar;
            break;
        }
    }
    if (ivars->barIndex == 0xFF) {
        Log("no MMIO BAR with a readable TxConfig found");
        goto fail;
    }

    ret = ivars->pciDevice->_CopyDeviceMemoryWithIndex(ivars->barIndex, &ivars->barMd, this);
    if (ret != kIOReturnSuccess) {
        Log("_CopyDeviceMemoryWithIndex failed: 0x%x", ret);
        goto fail;
    }
    ret = ivars->barMd->CreateMapping(0, 0, 0, 0, 0, &ivars->barMap);
    if (ret != kIOReturnSuccess) {
        Log("BAR CreateMapping failed: 0x%x", ret);
        goto fail;
    }
    barVirt = ivars->barMap->GetAddress();
    tp->mmio_addr = (volatile void *)barVirt;

    Log("RTL8127: BAR index %u mapped, TxConfig 0x%08x", ivars->barIndex, txConfig);

    /* Full chip identification + bring-up, same path as the kext. */
    if (!hw->rtl812xInit()) {
        Log("rtl812xInit() failed (unknown chip?)");
        goto fail;
    }

    /* Fiber (SFP+) only exists on the RTL8127ATF; the 0xD006 == 0x07 probe
     * is meaningful only for CFG_METHOD_41/42. Other chips are copper. */
    if (tp->mcfg == CFG_METHOD_41 || tp->mcfg == CFG_METHOD_42) {
        fiberReg = rtl8125_mac_ocp_read(tp, 0xD006);
        ivars->fiberMode = ((fiberReg & 0xFF) == 0x07);
    } else {
        fiberReg = 0;
        ivars->fiberMode = false;
    }
    Log("chip mcfg %u, maxSpeed %u, MAC-OCP 0xD006=0x%04x -> %{public}s", tp->mcfg,
        (unsigned int)tp->HwSuppMaxPhyLinkSpeed, fiberReg,
        ivars->fiberMode ? "RTL8127ATF fiber mode" : "copper/NIC mode");
    Log("MAC address %02x:%02x:%02x:%02x:%02x:%02x",
        hw->currMacAddr.bytes[0], hw->currMacAddr.bytes[1], hw->currMacAddr.bytes[2],
        hw->currMacAddr.bytes[3], hw->currMacAddr.bytes[4], hw->currMacAddr.bytes[5]);

    /* Put software TSO headers after the TX ring in the same DMA mapping. */
    ret = allocDmaBuffer(this, ivars->pciDevice, kTxDescSize + kTxHeaderSize,
                         &ivars->txRingMd, &ivars->txRingDma, &virt, &iova);
    if (ret != kIOReturnSuccess) {
        Log("tx ring alloc failed: 0x%x", ret);
        goto fail;
    }
    ivars->txRing = (volatile RtlDextTxDesc *)virt;
    hw->txPhyAddr = iova;

    ret = allocDmaBuffer(this, ivars->pciDevice, kRxDescSize,
                         &ivars->rxRingMd, &ivars->rxRingDma, &virt, &iova);
    if (ret != kIOReturnSuccess) {
        Log("rx ring alloc failed: 0x%x", ret);
        goto fail;
    }
    ivars->rxRing = (volatile RtlDextRxDesc *)virt;
    hw->rxPhyAddr = iova;

    ret = allocDmaBuffer(this, ivars->pciDevice, kStatSize,
                         &ivars->statMd, &ivars->statDma, &virt, &iova);
    if (ret != kIOReturnSuccess) {
        Log("stats alloc failed: 0x%x", ret);
        goto fail;
    }
    hw->statPhyAddr = iova;
    ivars->statData = (volatile RtlStatData *)virt;
    memset(virt, 0, kStatSize);

    memset((void *)ivars->txRing, 0, kTxDescSize);
    memset((void *)ivars->rxRing, 0, kRxDescSize);

    /* Dispatch queue + MSI interrupt. */
    ret = IODispatchQueue::Create("rtl8127-work", 0, 0, &ivars->workQueue);
    if (ret != kIOReturnSuccess) {
        Log("work queue creation failed: 0x%x", ret);
        goto fail;
    }

    ret = ivars->pciDevice->ConfigureInterrupts(kIOInterruptTypePCIMessaged, 1, 1, 0);
    if (ret != kIOReturnSuccess) {
        Log("MSI configuration failed: 0x%x", ret);
        goto fail;
    }

    ret = IOInterruptDispatchSource::Create(ivars->pciDevice, 0, ivars->workQueue,
                                            &ivars->intSource);
    if (ret != kIOReturnSuccess) {
        Log("interrupt source creation failed: 0x%x", ret);
        goto fail;
    }

    ret = CreateActionInterruptOccurred(sizeof(void *), &ivars->intAction);
    if (ret != kIOReturnSuccess) {
        Log("interrupt action creation failed: 0x%x", ret);
        goto fail;
    }
    ivars->intSource->SetHandler(ivars->intAction);
    ivars->intSource->SetEnable(true);

    /* Statistics timer, 5 s period, on the work queue. */
    if (IOTimerDispatchSource::Create(ivars->workQueue, &ivars->statsTimer) == kIOReturnSuccess &&
        CreateActionStatsTimerOccurred(sizeof(void *), &ivars->statsAction) == kIOReturnSuccess) {
        uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        ivars->statsTimer->SetHandler(ivars->statsAction);
        ivars->statsTimer->SetEnable(true);
        ivars->statsTimer->WakeAtTime(kIOTimerClockMonotonicRaw, now + 5ULL * 1000000000ULL, 0);
    } else {
        Log("stats timer not available");
    }

    /*
     * NDK pools + queues. Separate TX and RX pools: TX buffers are sized
     * for TSO packets, RX buffers for jumbo frames. Both are mapped into
     * this process (TSO patches the TCP header) and into the device.
     */
    {
        IOUserNetworkPacketBufferPoolOptions opts = {};
        opts.maxBuffersPerPacket = 1;
        opts.memorySegmentSize = 0;
        opts.poolFlags = (PoolFlagMapToDext | PoolFlagMapToDevice);
        opts.dmaSpecification.maxAddressBits = 64;

        opts.packetCount = kTxPoolPackets;
        opts.bufferCount = kTxPoolPackets;
        opts.bufferSize = kTxBufferSize;
        ret = IOUserNetworkPacketBufferPool::CreateWithOptions(ivars->pciDevice,
                                                               "RTL8127TxPool",
                                                               &opts, &ivars->txPool);
        if (ret != kIOReturnSuccess) {
            Log("tx packet pool creation failed: 0x%x", ret);
            goto fail;
        }

        opts.packetCount = kRxPoolPackets;
        opts.bufferCount = kRxPoolPackets;
        opts.bufferSize = kRxBufferSize;
        ret = IOUserNetworkPacketBufferPool::CreateWithOptions(ivars->pciDevice,
                                                               "RTL8127RxPool",
                                                               &opts, &ivars->rxPool);
        if (ret != kIOReturnSuccess) {
            Log("rx packet pool creation failed: 0x%x", ret);
            goto fail;
        }
    }

    /*
     * Media list, built BEFORE registerEthernetInterface(): the framework
     * asks getSupportedMediaArray() during registration, and with an empty
     * list the kernel interface ended up with no medium dictionary, an
     * empty active medium, link speed 0 and a failing media ioctl.
     * Derived from the chip's max PHY speed so 2.5G (8125) and
     * 5G (8126) parts don't advertise rates they can't reach. Fiber
     * (8127ATF) exposes the forced 10G/1G SerDes modes.
     */
    ivars->mediaCount = 0;
    ivars->mediaArray[ivars->mediaCount++] = kIOUserNetworkMediaEthernetAuto;
    if (ivars->fiberMode) {
        ivars->mediaArray[ivars->mediaCount++] = kIOUserNetworkMediaEthernet10GBaseSR;
        ivars->mediaArray[ivars->mediaCount++] = kIOUserNetworkMediaEthernet1000BaseSX;
    } else {
        UInt32 maxSpeed = tp->HwSuppMaxPhyLinkSpeed;

        if (maxSpeed >= SPEED_10000)
            ivars->mediaArray[ivars->mediaCount++] = kIOUserNetworkMediaEthernet10GBaseT;
        if (maxSpeed >= SPEED_5000)
            ivars->mediaArray[ivars->mediaCount++] = kIOUserNetworkMediaEthernet5000BaseT;
        if (maxSpeed >= SPEED_2500)
            ivars->mediaArray[ivars->mediaCount++] = kIOUserNetworkMediaEthernet2500BaseT;
        ivars->mediaArray[ivars->mediaCount++] = kIOUserNetworkMediaEthernet1000BaseT;
        ivars->mediaArray[ivars->mediaCount++] = kIOUserNetworkMediaEthernet100BaseTX;
        ivars->mediaArray[ivars->mediaCount++] = kIOUserNetworkMediaEthernet10BaseT;
    }
    ivars->currentMedia = kIOUserNetworkMediaEthernetAuto;

    ivars->txLock = IOLockAlloc();
    if (!ivars->txLock) {
        Log("tx lock allocation failed");
        goto fail;
    }

    /* TX: one submission/completion pair per service class, ids 0..3. */
    for (uint32_t i = 0; i < kNumTxQueues; i++) {
        ivars->txSubQueues[i] = IOUserNetworkTxSubmissionQueue::withPoolAndServiceClass(
            ivars->txPool, kTxServiceClasses[i], kTxPoolPackets, i, this,
            txQueryFreeSpace, txDequeueAction);
        ivars->txCompQueues[i] = IOUserNetworkTxCompletionQueue::withPool(
            ivars->txPool, kTxPoolPackets, i, this, txEnqueueAction);
        if (!ivars->txSubQueues[i] || !ivars->txCompQueues[i]) {
            Log("NDK tx queue %u creation failed", i);
            goto fail;
        }
    }
    ivars->rxSubQueue = IOUserNetworkRxSubmissionQueue::withPool(ivars->rxPool,
        kNumRxDesc, kNumRxDesc, kNumTxQueues, this, rxDequeueAction);
    ivars->rxCompQueue = IOUserNetworkRxCompletionQueue::withPool(ivars->rxPool,
        kNumRxDesc, kNumTxQueues, this, rxEnqueueAction);

    if (!ivars->rxSubQueue || !ivars->rxCompQueue) {
        Log("NDK rx queue creation failed");
        goto fail;
    }

    {
        IOUserNetworkPacketQueue *queues[2 * kNumTxQueues + 2];
        uint32_t n = 0;
        for (uint32_t i = 0; i < kNumTxQueues; i++) {
            queues[n++] = ivars->txSubQueues[i];
            queues[n++] = ivars->txCompQueues[i];
        }
        queues[n++] = ivars->rxSubQueue;
        queues[n++] = ivars->rxCompQueue;
        ether_addr_t mac = {};
        memcpy(mac.octet, hw->currMacAddr.bytes, 6);

        ret = registerEthernetInterface(mac, queues, n, ivars->txPool, ivars->rxPool);
        if (ret != kIOReturnSuccess) {
            Log("registerEthernetInterface failed: 0x%x", ret);
            goto fail;
        }
        /*
         * No bpfAttach(): on macOS 26.6 it panicked the kernel inside
         * IOSkywalkFamily (null dereference) when the previous instance of
         * this driver was replaced while tcpdump was attached to the
         * interface (panic-full-2026-09-12-000508). tcpdump therefore only
         * sees the frames the kernel's own host path produces on this
         * interface until Apple fixes that path.
         */
    }


    Log("started: datapath ready (TSO, jumbo up to %u), waiting for interface enable", kMaxMtu);

    RegisterService();
    return kIOReturnSuccess;

fail:
    if (ivars->opened) {
        ivars->pciDevice->Close(this, 0);
        ivars->opened = false;
    }
    Stop(provider, SUPERDISPATCH);
    return kIOReturnNoDevice;
}

kern_return_t IMPL(RTL8127Driver, Stop)
{
    RTL8127Driver_IVars *iv = ivars;

    if (!iv)
        return Stop(provider, SUPERDISPATCH);

    /*
     * The stats timer and the interrupt source run on workQueue, and their
     * Cancel() completes asynchronously there. Tearing down the rest (the
     * queue, rings, BAR mapping) and calling super::Stop() before both
     * completions ran crashed the dext in Cancel_Impl's block on every
     * unplug (SIGSEGV at 0x30). The last completion finishes the teardown.
     */
    IOTimerDispatchSource *timer = iv->statsTimer;
    IOInterruptDispatchSource *src = iv->intSource;
    iv->statsTimer = nullptr;
    iv->intSource = nullptr;
    __block uint32_t pending = (timer ? 1 : 0) + (src ? 1 : 0);

    void (^finish)(void) = ^{
        OSSafeReleaseNULL(iv->statsAction);
        OSSafeReleaseNULL(iv->intAction);

        freeDmaBuffer(&iv->txRingMd, &iv->txRingDma);
        freeDmaBuffer(&iv->rxRingMd, &iv->rxRingDma);
        freeDmaBuffer(&iv->statMd, &iv->statDma);

        OSSafeReleaseNULL(iv->barMap);
        OSSafeReleaseNULL(iv->barMd);
        /* workQueue: released in free(), this block runs on it. */

        /*
         * Return any packets the rings still hold, then release the NDK
         * queues and the pool (each created +1 in Start). The queues
         * reference the pool, so drop them first. Releasing the pool
         * reclaims every packet buffer it backs.
         */
        if (iv->rxPool) {
            for (uint32_t i = 0; i < kNumRxDesc; i++) {
                if (iv->rxPkt[i]) {
                    iv->rxPool->deallocatePacket(iv->rxPkt[i]);
                    iv->rxPkt[i] = nullptr;
                }
            }
        }
        if (iv->txPool) {
            for (uint32_t i = 0; i < kNumTxDesc; i++) {
                if (iv->txPkt[i]) {
                    iv->txPool->deallocatePacket(iv->txPkt[i]);
                    iv->txPkt[i] = nullptr;
                }
            }
        }
        for (uint32_t i = 0; i < kNumTxQueues; i++) {
            OSSafeReleaseNULL(iv->txSubQueues[i]);
            OSSafeReleaseNULL(iv->txCompQueues[i]);
        }
        OSSafeReleaseNULL(iv->rxSubQueue);
        OSSafeReleaseNULL(iv->rxCompQueue);
        OSSafeReleaseNULL(iv->txPool);
        OSSafeReleaseNULL(iv->rxPool);
        if (iv->txLock) {
            IOLockFree(iv->txLock);
            iv->txLock = nullptr;
        }

        if (iv->opened && iv->pciDevice) {
            iv->pciDevice->Close(this, 0);
            iv->opened = false;
        }
        Stop(provider, SUPERDISPATCH);
    };

    if (pending == 0) {
        finish();
        return kIOReturnSuccess;
    }
    if (timer) {
        timer->SetEnable(false);
        timer->Cancel(^{
            timer->release();
            if (__atomic_sub_fetch(&pending, 1, __ATOMIC_ACQ_REL) == 0)
                finish();
        });
    }
    if (src) {
        src->SetEnable(false);
        src->Cancel(^{
            src->release();
            if (__atomic_sub_fetch(&pending, 1, __ATOMIC_ACQ_REL) == 0)
                finish();
        });
    }
    return kIOReturnSuccess;
}

#pragma mark - NDK 2.1 LOCALONLY interface

IOReturn RTL8127Driver::setInterfaceEnable(bool enable)
{
    RTL8127Driver_IVars *iv = ivars;
    RTL8127Hw *hw = iv->hw;
    struct rtl8125_private *tp = &hw->linuxData;

    Log("setInterfaceEnable(%d)", enable);

    if (enable) {
        /* Full enable sequence, same as the kext rtl812xEnable(). */
        hw->rtl812xEnable();

        /*
         * The NDK queues start out disabled: until setEnable(true) the
         * framework never runs our dequeue actions nor delivers our
         * completions. Enable them once the hardware is configured.
         */
        for (uint32_t i = 0; i < kNumTxQueues; i++) {
            if (iv->txSubQueues[i])  iv->txSubQueues[i]->setEnable(true);
            if (iv->txCompQueues[i]) iv->txCompQueues[i]->setEnable(true);
        }
        if (iv->rxSubQueue)  iv->rxSubQueue->setEnable(true);
        if (iv->rxCompQueue) iv->rxCompQueue->setEnable(true);

        /* Hardware is configured: arm the RX ring and start the engines. */
        rxRingRefill(iv);
        if (iv->rxSubQueue)
            iv->rxSubQueue->requestDequeue();

        iv->interfaceEnabled = true;

        RTL_W8(tp, ChipCmd, CmdTxEnb | CmdRxEnb);
        RTL_W32(tp, IMR0_8125, hw->intrMask);

        updateLinkStatus(this, true);
        for (uint32_t i = 0; i < kNumTxQueues; i++)
            if (iv->txSubQueues[i])
                iv->txSubQueues[i]->requestDequeue();
    } else {
        iv->interfaceEnabled = false;
        iv->linkUp = false;

        IOLockLock(iv->txLock);
        hw->rtl812xDisable();
        txRingReclaim(this, true);
        IOLockUnlock(iv->txLock);

        for (uint32_t i = 0; i < kNumTxQueues; i++) {
            if (iv->txSubQueues[i])  { iv->txSubQueues[i]->setEnable(false); iv->txSubQueues[i]->purgePackets(); }
            if (iv->txCompQueues[i]) iv->txCompQueues[i]->setEnable(false);
        }
        if (iv->rxSubQueue)  iv->rxSubQueue->setEnable(false);
        if (iv->rxCompQueue) iv->rxCompQueue->setEnable(false);

        /* Drop ring-held rx packets back into the pool. */
        for (uint32_t i = 0; i < kNumRxDesc; i++) {
            if (iv->rxPkt[i]) {
                iv->rxPool->deallocatePacket(iv->rxPkt[i]);
                iv->rxPkt[i] = nullptr;
            }
        }
        IOReturn linkRet = reportLinkStatus(kIOUserNetworkLinkStatusInactive, iv->currentMedia);
        Log("interface disabled, reportLinkStatus 0x%x", linkRet);
    }
    return kIOReturnSuccess;
}

IOReturn RTL8127Driver::setPromiscuousModeEnable(bool enable)
{
    RTL8127Hw *hw = ivars->hw;

    if (enable)
        set_bit(__PROMISC, &hw->stateFlags);
    else
        clear_bit(__PROMISC, &hw->stateFlags);

    hw->applyRxMode();
    return kIOReturnSuccess;
}

IOReturn RTL8127Driver::setAllMulticastModeEnable(bool enable)
{
    RTL8127Hw *hw = ivars->hw;

    hw->multicastFilter = enable ? 0xffffffffffffffffULL : 0;
    if (enable)
        set_bit(__M_CAST, &hw->stateFlags);
    else
        clear_bit(__M_CAST, &hw->stateFlags);

    hw->applyRxMode();
    return kIOReturnSuccess;
}

/*
 * Multicast list from the stack (the modern NDK entry point; the RPC
 * variant below is the deprecated one). Without this override the default
 * implementation rejects the request and the interface never joins any
 * link-layer multicast group: no mDNS, no IPv6 solicited-node groups, so
 * nobody on the LAN can resolve our IPv6 addresses. Program the 64-bit
 * hash filter the way the kext's setMulticastList() does.
 */
static uint32_t etherCrc(const uint8_t *data, int length)
{
    uint32_t crc = 0xffffffff;
    while (--length >= 0) {
        uint8_t octet = *data++;
        for (int bit = 0; bit < 8; bit++, octet >>= 1)
            crc = (crc << 1) ^ ((((int32_t)crc < 0) ^ (octet & 1)) ? 0x04c11db7U : 0);
    }
    return crc;
}

IOReturn RTL8127Driver::setMulticastAddresses(const ether_addr_t *addresses, uint32_t count)
{
    RTL8127Hw *hw = ivars->hw;
    uint64_t filter = 0;

    if (count > 32 || !addresses) {
        filter = 0xffffffffffffffffULL;
    } else {
        for (uint32_t i = 0; i < count; i++) {
            uint32_t bit = etherCrc(addresses[i].octet, 6) >> 26;
            filter |= (1ULL << (bit & 0x3f));
        }
        filter = OSSwapInt64(filter);
    }
    hw->multicastFilter = filter;
    if (count)
        set_bit(__M_CAST, &hw->stateFlags);
    else
        clear_bit(__M_CAST, &hw->stateFlags);
    hw->applyRxMode();
    Log("multicast list: %u addresses, filter 0x%016llx", count, filter);
    return kIOReturnSuccess;
}

IOReturn RTL8127Driver::getSupportedMediaArray(MediaWord *mediaArray, uint32_t *mediaCount)
{
    if (!mediaCount)
        return kIOReturnBadArgument;

    /*
     * The framework calls this with a real array and *mediaCount == 0: the
     * count is an output, not the array's capacity (the kernel side sizes its
     * buffer for 256 media words, as SIOCGIFMEDIA's ifm_count shows for every
     * Skywalk netif). Reading 0 as the capacity returned an empty list, which
     * the kernel turned into EIO for "ifconfig enX" (SIOCGIFXMEDIA). A
     * non-zero count still bounds the copy.
     */
    uint32_t capacity = mediaArray ? *mediaCount : 0;
    if (mediaArray) {
        uint32_t limit = capacity ? capacity : ivars->mediaCount;
        uint32_t n = (limit < ivars->mediaCount) ? limit : ivars->mediaCount;
        for (uint32_t i = 0; i < n; i++)
            mediaArray[i] = ivars->mediaArray[i];
        *mediaCount = n;
    } else {
        *mediaCount = ivars->mediaCount;
    }
    if (__atomic_fetch_add(&ivars->mediaQueryLogged, 1U, __ATOMIC_RELAXED) < 12)
        Log("getSupportedMediaArray: array %{public}s capacity %u available %u returned %u",
            mediaArray ? "set" : "NULL", capacity, ivars->mediaCount, *mediaCount);
    return kIOReturnSuccess;
}

MediaWord RTL8127Driver::getInitialMedia()
{
    return kIOUserNetworkMediaEthernetAuto;
}

IOReturn RTL8127Driver::handleChosenMedia(MediaWord chosenMedia)
{
    RTL8127Hw *hw = ivars->hw;
    struct rtl8125_private *tp = &hw->linuxData;
    uint32_t speed;

    switch (chosenMedia) {
        case kIOUserNetworkMediaEthernet10GBaseSR:
        case kIOUserNetworkMediaEthernet10GBaseT:
            speed = SPEED_10000;
            break;
        case kIOUserNetworkMediaEthernet1000BaseSX:
        case kIOUserNetworkMediaEthernet1000BaseT:
            speed = SPEED_1000;
            break;
        case kIOUserNetworkMediaEthernet5000BaseT:
            speed = SPEED_5000;
            break;
        case kIOUserNetworkMediaEthernet2500BaseT:
            speed = SPEED_2500;
            break;
        default:
            speed = SPEED_10000;
            break;
    }
    ivars->currentMedia = chosenMedia;

    if (ivars->interfaceEnabled)
        hw->rtl812xSetPhyMedium(tp, AUTONEG_ENABLE, speed, DUPLEX_FULL, tp->advertising);

    return kIOReturnSuccess;
}

IOReturn RTL8127Driver::setMaxTransferUnit(uint32_t mtu)
{
    RTL8127Hw *hw = ivars->hw;
    struct rtl8125_private *tp = &hw->linuxData;

    if (mtu < ETH_ZLEN || mtu > kMaxMtu)
        return kIOReturnUnsupported;

    hw->mtu = mtu;

    /* Same bookkeeping as the kext setMaxPacketSize(). */
    tp->rms = mtu + VLAN_ETH_HLEN + ETH_FCS_LEN;
    tp->eee.tx_lpi_timer = mtu + ETH_HLEN + 0x20;
    if (ivars->interfaceEnabled)
        RTL_W16(tp, RxMaxSize, tp->rms);

    Log("MTU %u (rms %u)", mtu, (unsigned int)tp->rms);
    return kIOReturnSuccess;
}

/*
 * Despite the name this is the MAXIMUM the interface supports, not the
 * current MTU: IOSkywalkFamily queries it once at registration and publishes
 * it as IOMaxPacketSize / IOMaxTransferUnit, and "ifconfig enX mtu N" is
 * refused with EINVAL above that value without ever reaching the dext.
 * Returning the current MTU here (1500) locked the interface at 1500.
 */
uint32_t RTL8127Driver::getMaxTransferUnit()
{
    return kMaxMtu;
}

uint32_t RTL8127Driver::getHardwareAssists()
{
    uint32_t assists = (kIOUserNetworkHWAssistTxChecksumIPHdr |
                        kIOUserNetworkHWAssistTxChecksumTCP |
                        kIOUserNetworkHWAssistTxChecksumUDP |
                        kIOUserNetworkHWAssistRxChecksum);

    if (ivars->tsoEnabled)
        assists |= (kIOUserNetworkHWAssistTSO4 | kIOUserNetworkHWAssistTSO6);
    return assists;
}

IOReturn RTL8127Driver::setHardwareAssists(uint32_t hardwareAssists, uint32_t hardwareAssistsMask)
{
    if (hardwareAssistsMask & (kIOUserNetworkHWAssistTSO4 | kIOUserNetworkHWAssistTSO6)) {
        ivars->tsoEnabled = (hardwareAssists & (kIOUserNetworkHWAssistTSO4 | kIOUserNetworkHWAssistTSO6)) != 0;
        Log("TSO %{public}s by the stack", ivars->tsoEnabled ? "enabled" : "disabled");
    }
    return kIOReturnSuccess;
}

IOReturn RTL8127Driver::getTSOOptions(IOUserNetworkTSOOptions *options)
{
    if (!options)
        return kIOReturnBadArgument;

    /* Largest TSO packet we accept: it has to fit in one TX buffer. */
    options->tso_mtu4 = kTsoMaxPacket;
    options->tso_mtu6 = kTsoMaxPacket;
    return kIOReturnSuccess;
}

IOReturn RTL8127Driver::getHardwareAddress(ether_addr_t *addr)
{
    if (!addr)
        return kIOReturnBadArgument;

    memcpy(addr->octet, ivars->hw->currMacAddr.bytes, 6);
    return kIOReturnSuccess;
}

#pragma mark - legacy RPC interface (still pure virtual upstream)

kern_return_t IMPL(RTL8127Driver, SetInterfaceEnable)
{
    return setInterfaceEnable(isEnable);
}

kern_return_t IMPL(RTL8127Driver, SetPromiscuousModeEnable)
{
    return setPromiscuousModeEnable(enable);
}

kern_return_t IMPL(RTL8127Driver, SetMulticastAddresses)
{
    return setMulticastAddresses((const ether_addr_t *)addresses, count);
}

kern_return_t IMPL(RTL8127Driver, SetAllMulticastModeEnable)
{
    return setAllMulticastModeEnable(enable);
}

kern_return_t IMPL(RTL8127Driver, SelectMediaType)
{
    return handleChosenMedia(mediaType);
}

kern_return_t IMPL(RTL8127Driver, SetWakeOnMagicPacketEnable)
{
    return kIOReturnUnsupported;
}

kern_return_t IMPL(RTL8127Driver, SetMTU)
{
    return setMaxTransferUnit(mtu);
}

kern_return_t IMPL(RTL8127Driver, GetMaxTransferUnit)
{
    if (!mtu)
        return kIOReturnBadArgument;
    *mtu = kMaxMtu;
    return kIOReturnSuccess;
}

kern_return_t IMPL(RTL8127Driver, SetHardwareAssists)
{
    return kIOReturnSuccess;
}

kern_return_t IMPL(RTL8127Driver, GetHardwareAssists)
{
    if (!hardwareAssists)
        return kIOReturnBadArgument;
    *hardwareAssists = getHardwareAssists();
    return kIOReturnSuccess;
}
