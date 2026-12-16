#include "mrc-header.h"

namespace ns3
{

NS_OBJECT_ENSURE_REGISTERED(MrcHeader);

MrcHeader::MrcHeader() = default;

TypeId
MrcHeader::GetTypeId()
{
    static TypeId tid = TypeId("ns3::MrcHeader")
                            .SetParent<Header>()
                            .SetGroupName("PrbMrc")
                            .AddConstructor<MrcHeader>();
    return tid;
}

TypeId
MrcHeader::GetInstanceTypeId() const
{
    return GetTypeId();
}

uint32_t
MrcHeader::GetSerializedSize() const
{
    return HEADER_BYTES;
}

void
MrcHeader::Serialize(Buffer::Iterator start) const
{
    start.WriteU8(m_type);
    start.WriteU8(m_flags);
    start.WriteU8(m_uplinkTag);
    start.WriteU8(m_hopCount);
    start.WriteHtonU32(m_flowId);
    start.WriteHtonU16(m_srcHost);
    start.WriteHtonU16(m_dstHost);
    start.WriteHtonU64(m_seqno);
    start.WriteHtonU64(m_cumAck);
    start.WriteHtonU64(m_sendTsNs);
    start.WriteHtonU64(m_auxTsNs);
    start.WriteHtonU32(m_pacerNo);
    start.WriteHtonU32(m_intQdelayNs);
    start.WriteHtonU16(m_ev);
    start.WriteHtonU16(m_payloadBytes);
    start.WriteHtonU16(m_pathId);
    start.WriteHtonU16(m_cwEpoch);
    start.WriteU8(m_cwPhase);
    start.WriteU8(m_congaCe);
    start.WriteU8(m_congaFbPath);
    start.WriteU8(m_congaFbCe);
}

uint32_t
MrcHeader::Deserialize(Buffer::Iterator start)
{
    m_type = start.ReadU8();
    m_flags = start.ReadU8();
    m_uplinkTag = start.ReadU8();
    m_hopCount = start.ReadU8();
    m_flowId = start.ReadNtohU32();
    m_srcHost = start.ReadNtohU16();
    m_dstHost = start.ReadNtohU16();
    m_seqno = start.ReadNtohU64();
    m_cumAck = start.ReadNtohU64();
    m_sendTsNs = start.ReadNtohU64();
    m_auxTsNs = start.ReadNtohU64();
    m_pacerNo = start.ReadNtohU32();
    m_intQdelayNs = start.ReadNtohU32();
    m_ev = start.ReadNtohU16();
    m_payloadBytes = start.ReadNtohU16();
    m_pathId = start.ReadNtohU16();
    m_cwEpoch = start.ReadNtohU16();
    m_cwPhase = start.ReadU8();
    m_congaCe = start.ReadU8();
    m_congaFbPath = start.ReadU8();
    m_congaFbCe = start.ReadU8();
    return HEADER_BYTES;
}

void
MrcHeader::Print(std::ostream& os) const
{
    os << "MrcHeader(type=" << static_cast<uint32_t>(m_type)
       << " flow=" << m_flowId << " src=" << m_srcHost << " dst=" << m_dstHost
       << " seq=" << m_seqno << " cum=" << m_cumAck << " ev=" << m_ev
       << " flags=0x" << std::hex << static_cast<uint32_t>(m_flags) << std::dec << ")";
}

NS_OBJECT_ENSURE_REGISTERED(MrcSackBitmapTag);

TypeId
MrcSackBitmapTag::GetTypeId()
{
    static TypeId tid = TypeId("ns3::MrcSackBitmapTag")
                            .SetParent<Tag>()
                            .SetGroupName("PrbMrc")
                            .AddConstructor<MrcSackBitmapTag>();
    return tid;
}

TypeId
MrcSackBitmapTag::GetInstanceTypeId() const
{
    return GetTypeId();
}

uint32_t
MrcSackBitmapTag::GetSerializedSize() const
{
    return 10;
}

void
MrcSackBitmapTag::Serialize(TagBuffer i) const
{
    i.WriteU64(m_bitmap);
    i.WriteU16(static_cast<uint16_t>(m_sackOffset));
}

void
MrcSackBitmapTag::Deserialize(TagBuffer i)
{
    m_bitmap = i.ReadU64();
    m_sackOffset = static_cast<int16_t>(i.ReadU16());
}

void
MrcSackBitmapTag::Print(std::ostream& os) const
{
    os << "MrcSackBitmapTag(offset=" << m_sackOffset << " bm=0x" << std::hex << m_bitmap << std::dec << ")";
}

NS_OBJECT_ENSURE_REGISTERED(MrcTxSeqTag);

TypeId
MrcTxSeqTag::GetTypeId()
{
    static TypeId tid = TypeId("ns3::MrcTxSeqTag")
                            .SetParent<Tag>()
                            .SetGroupName("PrbMrc")
                            .AddConstructor<MrcTxSeqTag>();
    return tid;
}

TypeId
MrcTxSeqTag::GetInstanceTypeId() const
{
    return GetTypeId();
}

uint32_t
MrcTxSeqTag::GetSerializedSize() const
{
    return 8;
}

void
MrcTxSeqTag::Serialize(TagBuffer i) const
{
    i.WriteU64(m_txSeq);
}

void
MrcTxSeqTag::Deserialize(TagBuffer i)
{
    m_txSeq = i.ReadU64();
}

void
MrcTxSeqTag::Print(std::ostream& os) const
{
    os << "MrcTxSeqTag(txSeq=" << m_txSeq << ")";
}

} // namespace ns3
