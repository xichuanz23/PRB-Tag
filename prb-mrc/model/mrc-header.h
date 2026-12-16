#ifndef MRC_HEADER_H
#define MRC_HEADER_H

#include "ns3/header.h"
#include "ns3/tag.h"
#include <cstdint>
#include <vector>

namespace ns3
{

enum MrcPacketType : uint8_t
{
    MRC_DATA = 0,
    MRC_ACK = 1,
    MRC_NACK = 2,
    MRC_PULL = 3,
    MRC_CW_REPLY = 4,
    MRC_CW_NOTIFY = 5,
    MRC_PROBE = 6,     // LAPS in-band data-priority active probe (measures forwarding OWD)
    MRC_LOW_PROBE = 7, // Rondo strict lowest-priority active probe (discovers spare bandwidth)
    MRC_PROBE_ACK = 8  // High-priority probe reply carrying exact OWD and ECN status
};

enum MrcFlags : uint8_t
{
    MRC_FLAG_ECN = 1u << 0,
    MRC_FLAG_ECN_ECHO = 1u << 1,
    MRC_FLAG_LAST = 1u << 2,
    MRC_FLAG_TRIMMED = 1u << 3,
    MRC_FLAG_DUP_ACK = 1u << 4,
    MRC_FLAG_CW_INIT = 1u << 5,
    MRC_FLAG_CW_TAIL = 1u << 6,
    MRC_FLAG_RETX = 1u << 7
};

/**
 * \brief Fixed 64-byte OCP MRC / UEC transport + telemetry header for NS-3.
 *
 * Wire layout (64 bytes total, matching standard 64B control/header frame):
 *  - type(1), flags(1), uplinkTag(1), hopCount(1)              =  4 B
 *  - flowId(4), srcHost(2), dstHost(2)                         =  8 B
 *  - seqno(8), cumAck(8)                                       = 16 B
 *  - sendTsNs(8), fwdDelayOrTailTsNs(8)                        = 16 B
 *  - pacerNo(4), intQdelayNs(4)                                =  8 B
 *  - ev(2), payloadBytes(2), pathId(2), cwEpoch(2)             =  8 B
 *  - cwPhase(1), congaCe(1), congaFbPath(1), congaFbCe(1)      =  4 B
 * Total = 64 bytes.
 */
class MrcHeader : public Header
{
  public:
    static constexpr uint32_t HEADER_BYTES = 64;

    MrcHeader();
    ~MrcHeader() override = default;

    static TypeId GetTypeId();
    TypeId GetInstanceTypeId() const override;
    uint32_t GetSerializedSize() const override;
    void Serialize(Buffer::Iterator start) const override;
    uint32_t Deserialize(Buffer::Iterator start) override;
    void Print(std::ostream& os) const override;

    // Basic fields
    void SetType(uint8_t t) { m_type = t; }
    uint8_t GetType() const { return m_type; }

    void SetFlags(uint8_t f) { m_flags = f; }
    uint8_t GetFlags() const { return m_flags; }
    void AddFlag(uint8_t f) { m_flags |= f; }
    bool HasFlag(uint8_t f) const { return (m_flags & f) != 0; }

    // PRB-Tag stateless 1-byte source-ToR egress tag:
    //   bits [7:2] = 6-bit local port ID (0..63)
    //   bits [1:0] = 2-bit local rate code (0=100%, 1=50%, 2=25%, 3=12.5%)
    void SetUplinkTag(uint8_t tag) { m_uplinkTag = tag; }
    uint8_t GetUplinkTag() const { return m_uplinkTag; }
    static uint8_t PackUplinkTag(uint8_t portId, uint8_t rateCode)
    {
        return static_cast<uint8_t>(((portId & 0x3Fu) << 2) | (rateCode & 0x03u));
    }
    static uint8_t UnpackPortId(uint8_t tag) { return static_cast<uint8_t>((tag >> 2) & 0x3Fu); }
    static uint8_t UnpackRateCode(uint8_t tag) { return static_cast<uint8_t>(tag & 0x03u); }
    static uint8_t EncodeRateCode(double ratio)
    {
        if (ratio >= 0.75) return 0;
        if (ratio >= 0.375) return 1;
        if (ratio >= 0.1875) return 2;
        return 3;
    }
    static double DecodeRateCode(uint8_t code)
    {
        switch (code & 0x03u)
        {
        case 0: return 1.0;
        case 1: return 0.5;
        case 2: return 0.25;
        default: return 0.125;
        }
    }

    void SetHopCount(uint8_t h) { m_hopCount = static_cast<uint8_t>((m_hopCount & 0x80u) | (h & 0x7Fu)); }
    uint8_t GetHopCount() const { return static_cast<uint8_t>(m_hopCount & 0x7Fu); }

    // 1-bit OCP MRC 1.0 Sec. 7.5.2 BTH.AR immediate-SACK trigger (packed in unused bit 7 of m_hopCount; 0 extra bytes)
    void SetAckReq(bool req)
    {
        if (req) m_hopCount |= 0x80u;
        else m_hopCount &= 0x7Fu;
    }
    bool GetAckReq() const { return (m_hopCount & 0x80u) != 0; }

    void SetFlowId(uint32_t fid) { m_flowId = fid; }
    uint32_t GetFlowId() const { return m_flowId; }

    void SetSrcHost(uint16_t s) { m_srcHost = s; }
    uint16_t GetSrcHost() const { return m_srcHost; }

    void SetDstHost(uint16_t d) { m_dstHost = d; }
    uint16_t GetDstHost() const { return m_dstHost; }

    void SetSeqno(uint64_t s) { m_seqno = s; }
    uint64_t GetSeqno() const { return m_seqno; }

    void SetCumAck(uint64_t c) { m_cumAck = c; }
    uint64_t GetCumAck() const { return m_cumAck; }

    void SetSendTsNs(uint64_t ts) { m_sendTsNs = ts; }
    uint64_t GetSendTsNs() const { return m_sendTsNs; }

    void SetAuxTsNs(uint64_t ts) { m_auxTsNs = ts; }
    uint64_t GetAuxTsNs() const { return m_auxTsNs; }

    void SetPacerNo(uint32_t p) { m_pacerNo = p; }
    uint32_t GetPacerNo() const { return m_pacerNo; }

    void SetIntQdelayNs(uint32_t qd) { m_intQdelayNs = qd; }
    uint32_t GetIntQdelayNs() const { return m_intQdelayNs; }
    void UpdateIntQdelayNs(uint32_t qd)
    {
        if (qd > m_intQdelayNs) m_intQdelayNs = qd;
    }

    void SetEv(uint16_t ev) { m_ev = ev; }
    uint16_t GetEv() const { return m_ev; }

    void SetPayloadBytes(uint16_t b) { m_payloadBytes = b; }
    uint16_t GetPayloadBytes() const { return m_payloadBytes; }

    // Switch-side LB fields (ConWeave, CONGA, LetFlow)
    void SetPathId(uint16_t pid) { m_pathId = pid; }
    uint16_t GetPathId() const { return m_pathId; }

    void SetCwEpoch(uint16_t ep) { m_cwEpoch = ep; }
    uint16_t GetCwEpoch() const { return m_cwEpoch; }

    void SetCwPhase(uint8_t ph) { m_cwPhase = ph; }
    uint8_t GetCwPhase() const { return m_cwPhase; }

    void SetCongaCe(uint8_t ce) { m_congaCe = ce; }
    uint8_t GetCongaCe() const { return m_congaCe; }

    void SetCongaFbPath(uint8_t p) { m_congaFbPath = p; }
    uint8_t GetCongaFbPath() const { return m_congaFbPath; }

    void SetCongaFbCe(uint8_t ce) { m_congaFbCe = ce; }
    uint8_t GetCongaFbCe() const { return m_congaFbCe; }

    bool IsHighPriority() const
    {
        return (m_type != MRC_DATA && m_type != MRC_PROBE && m_type != MRC_LOW_PROBE) ||
               HasFlag(MRC_FLAG_TRIMMED);
    }
    bool IsLowPriorityProbe() const { return m_type == MRC_LOW_PROBE; }

  private:
    uint8_t m_type{MRC_DATA};
    uint8_t m_flags{0};
    uint8_t m_uplinkTag{0};
    uint8_t m_hopCount{0};
    uint32_t m_flowId{0};
    uint16_t m_srcHost{0};
    uint16_t m_dstHost{0};
    uint64_t m_seqno{0};
    uint64_t m_cumAck{0};
    uint64_t m_sendTsNs{0};
    uint64_t m_auxTsNs{0}; // fwdDelayNs on ACK; cwTailTsNs on ConWeave DATA
    uint32_t m_pacerNo{0};
    uint32_t m_intQdelayNs{0};
    uint16_t m_ev{0};
    uint16_t m_payloadBytes{0};
    uint16_t m_pathId{0xFFFF};
    uint16_t m_cwEpoch{0};
    uint8_t m_cwPhase{0};
    uint8_t m_congaCe{0};
    uint8_t m_congaFbPath{0xFF};
    uint8_t m_congaFbCe{0xFF};
};

/**
 * \brief OCP MRC 1.0 Sec. 7.5.2.2 64-bit SETH SACK reception bitmap + signed 16-bit sack_offset (10 B).
 *
 * Bit i in [0..63] indicates that out-of-order PSN (cack_psn + sack_offset + i) has been received
 * and buffered at the responder, where sack_offset = sack_base - cack_psn (2's-complement int16).
 */
class MrcSackBitmapTag : public Tag
{
  public:
    static TypeId GetTypeId();
    TypeId GetInstanceTypeId() const override;
    uint32_t GetSerializedSize() const override;
    void Serialize(TagBuffer i) const override;
    void Deserialize(TagBuffer i) override;
    void Print(std::ostream& os) const override;

    void Clear()
    {
        m_bitmap = 0;
        m_sackOffset = 0;
    }
    void SetSackOffset(int16_t off) { m_sackOffset = off; }
    int16_t GetSackOffset() const { return m_sackOffset; }
    uint64_t GetBitmap() const { return m_bitmap; }
    void SetBit(uint32_t idx)
    {
        if (idx < 64u) m_bitmap |= (1ULL << idx);
    }
    bool HasAny() const { return m_bitmap != 0; }
    void ExtractSeqs(uint64_t cumAck, uint32_t mss, std::vector<uint64_t>& out) const
    {
        uint64_t bm = m_bitmap;
        while (bm != 0)
        {
            uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bm));
            int64_t psnOff = static_cast<int64_t>(m_sackOffset) + static_cast<int64_t>(bit);
            if (psnOff >= 0)
            {
                out.push_back(cumAck + 1ULL + static_cast<uint64_t>(psnOff) * mss);
            }
            bm &= (bm - 1ULL);
        }
    }

  private:
    uint64_t m_bitmap{0};
    int16_t m_sackOffset{0};
};

/**
 * \brief Out-of-band per-QP monotonic transmission-attempt sequence tag (tx_seq).
 *
 * Distinct from packet sequence number (PSN): incremented on every transmission attempt
 * (including retransmissions) so observations are totally ordered by (t_send, tx_seq)
 * even when multiple packets leave a burst loop at identical simulation timestamp.
 */
class MrcTxSeqTag : public Tag
{
  public:
    static TypeId GetTypeId();
    TypeId GetInstanceTypeId() const override;
    uint32_t GetSerializedSize() const override;
    void Serialize(TagBuffer i) const override;
    void Deserialize(TagBuffer i) override;
    void Print(std::ostream& os) const override;

    void SetTxSeq(uint64_t seq) { m_txSeq = seq; }
    uint64_t GetTxSeq() const { return m_txSeq; }

  private:
    uint64_t m_txSeq{0};
};

} // namespace ns3

#endif // MRC_HEADER_H
