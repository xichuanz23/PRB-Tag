#include "prb-mrc-tests.h"

#include "ns3/test.h"

namespace ns3
{

class PrbMrcInvariantTestCase : public TestCase
{
  public:
    PrbMrcInvariantTestCase(const std::string& name, void (*fn)())
        : TestCase(name),
          m_fn(fn)
    {
    }

  private:
    void DoRun() override
    {
        try
        {
            m_fn();
        }
        catch (const std::exception& ex)
        {
            NS_TEST_ASSERT_MSG_EQ(true, false, ex.what());
        }
    }

    void (*m_fn)();
};

class PrbMrcTestSuite : public TestSuite
{
  public:
    PrbMrcTestSuite()
        : TestSuite("prb-mrc", Type::UNIT)
    {
        AddTestCase(new PrbMrcInvariantTestCase("duplicate-and-stale-nack",
                                                &PrbMrcTestAccessor::TestDuplicateAndStaleNackSuppression),
                    Duration::QUICK);
        AddTestCase(new PrbMrcInvariantTestCase("duplicate-trimmed-no-nack-pull",
                                                &PrbMrcTestAccessor::TestDuplicateTrimmedNoNackOrPull),
                    Duration::QUICK);
        AddTestCase(new PrbMrcInvariantTestCase("duplicate-ack-no-cc-rtt",
                                                &PrbMrcTestAccessor::TestDuplicateAckNoCcOrRttPollution),
                    Duration::QUICK);
        AddTestCase(new PrbMrcInvariantTestCase("full-blackhole-wire-and-trimmed",
                                                &PrbMrcTestAccessor::TestFullBlackholeDropsInFlightWireAndClassifiesTrimmed),
                    Duration::QUICK);
        AddTestCase(new PrbMrcInvariantTestCase("per-group-ring-barriers-flowid",
                                                &PrbMrcTestAccessor::TestPerGroupIndependentRingBarriersAndFlowIdCheck),
                    Duration::QUICK);
        AddTestCase(new PrbMrcInvariantTestCase("laps-nack-parity-and-delivery",
                                                &PrbMrcTestAccessor::TestLapsNackParityAndUniqueDelivery),
                    Duration::QUICK);
        AddTestCase(new PrbMrcInvariantTestCase("reordered-late-ack-after-cumack",
                                                &PrbMrcTestAccessor::TestReorderedLateAckAfterCumAckAcceptedOnce),
                    Duration::QUICK);
    }
};

static PrbMrcTestSuite g_prbMrcTestSuite;

} // namespace ns3
