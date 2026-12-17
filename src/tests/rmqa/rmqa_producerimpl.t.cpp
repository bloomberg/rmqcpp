// Copyright 2020-2023 Bloomberg Finance L.P.
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <rmqa_producerimpl.h>

#include <rmqp_producertracing.h>

#include <rmqa_tracingtagger.h>

#include <rmqamqp_framer.h>
#include <rmqamqpt_fieldvalue.h>
#include <rmqtestutil_mockchannel.t.h>
#include <rmqtestutil_mockeventloop.t.h>
#include <rmqtestutil_nestedfieldtable.h>
#include <rmqtestutil_savethreadid.h>
#include <rmqtestutil_testsuite.t.h>

#include <rmqa_compressiontransformer.h>
#include <rmqp_messagetransformer.h>
#include <rmqp_producer.h>
#include <rmqt_confirmresponse.h>
#include <rmqt_fieldvalue.h>
#include <rmqt_message.h>
#include <rmqt_properties.h>
#include <rmqt_queue.h>
#include <rmqt_simpleendpoint.h>
#include <rmqt_topology.h>

#include <bdlf_bind.h>
#include <bslmt_threadutil.h>
#include <bsls_asserttest.h>
#include <bsls_review.h>
#include <bsls_systemtime.h>
#include <bsls_timeinterval.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_utility.h>
#include <bsl_vector.h>

using namespace BloombergLP;
using namespace ::testing;
using namespace bdlf::PlaceHolders;

namespace {

class ConfirmCallback {
  public:
    virtual ~ConfirmCallback() {}
    virtual void onConfirm(const rmqt::Message&,
                           const bsl::string& routingKey,
                           const rmqt::ConfirmResponse& confirmResponse) = 0;
};

class MockProducerTracing : public rmqp::ProducerTracing {
  public:
    struct MockContext : rmqp::ProducerTracing::Context {
        MOCK_METHOD1(response, void(const rmqt::ConfirmResponse& confirm));
    };

    MockProducerTracing()
    {
        ON_CALL(*this, createAndTag(_, _, _, _))
            .WillByDefault(Return(bsl::make_shared<MockContext>()));
    }

    MOCK_CONST_METHOD4(
        createAndTag,
        bsl::shared_ptr<Context>(
            rmqt::Properties* properties,
            const bsl::string& routingKey,
            const bsl::string& exchangeName,
            const bsl::shared_ptr<const rmqt::Endpoint>& endpoint));
};

class MockConfirmCallback : public ConfirmCallback {
  public:
    MOCK_METHOD3(onConfirm,
                 void(const rmqt::Message&,
                      const bsl::string&,
                      const rmqt::ConfirmResponse& confirmResponse));
};

const char k_INJECTED_KEY[]   = "injected-header";
const char k_INJECTED_VALUE[] = "injected-value";

/// Stands in for a tracing implementation which injects a header in place, as
/// the real hooks do.
bsl::shared_ptr<rmqp::ProducerTracing::Context>
tagWithHeader(rmqt::Properties* properties,
              const bsl::string&,
              const bsl::string&,
              const bsl::shared_ptr<const rmqt::Endpoint>&)
{
    if (!properties->headers) {
        properties->headers = bsl::make_shared<rmqt::FieldTable>();
    }
    (*properties->headers)[k_INJECTED_KEY] = bsl::string(k_INJECTED_VALUE);

    return bsl::make_shared<MockProducerTracing::MockContext>();
}

MATCHER_P(ExchangeHandleNameEq, expected, "")
{
    bsl::shared_ptr<rmqt::Exchange> exch = arg.lock();

    if (!exch) {
        return false;
    }

    return exch->name() == expected->name();
}

enum ProducerType { PRODUCER, TRACING_PRODUCER };

int reviewViolationCount = 0;

void countReviewViolation(const bsls::ReviewViolation&)
{
    ++reviewViolationCount;
}

int expectedReviewViolations(int violations)
{
#ifdef BSLS_REVIEW_OPT_IS_ACTIVE
    return violations;
#else
    (void)violations;
    return 0;
#endif
}

} // namespace

class ProducerImplTests : public TestWithParam<ProducerType> {
  public:
    struct PrintParamName {
        template <class ParamType>
        const char* operator()(const TestParamInfo<ParamType>& info) const
        {
            switch (info.param) {
                case TRACING_PRODUCER:
                    return "TracingProducer";
                default:
                    return "Producer";
            }
        }
    };

  protected:
    bsl::shared_ptr<rmqt::Queue> d_queue;
    bsl::shared_ptr<MockConfirmCallback> d_mockCallback;
    rmqp::Producer::ConfirmationCallback d_callback; // Calls d_mockCallback
    bdlmt::ThreadPool d_threadPool;
    rmqtestutil::MockEventLoop d_eventLoop;
    bsl::shared_ptr<StrictMock<rmqtestutil::MockSendChannel> >
        d_mockSendChannel;
    rmqt::Topology d_topology;
    rmqt::Message d_message;
    bsl::shared_ptr<rmqt::Exchange> d_exchange;
    bsls::TimeInterval d_timeout;
    bsl::shared_ptr<MockProducerTracing> d_tracing;
    bsl::shared_ptr<rmqa::ProducerImpl::Factory> d_factory;

    ProducerImplTests()
    : d_queue(bsl::make_shared<rmqt::Queue>("test-queue"))
    , d_mockCallback(bsl::make_shared<MockConfirmCallback>())
    , d_callback(bdlf::BindUtil::bind(&MockConfirmCallback::onConfirm,
                                      d_mockCallback.get(),
                                      _1,
                                      _2,
                                      _3))
    , d_threadPool(bslmt::ThreadAttributes(), 0, 5, 5)
    , d_eventLoop()
    , d_mockSendChannel(
          bsl::make_shared<StrictMock<rmqtestutil::MockSendChannel> >())
    , d_topology()
    , d_message(bsl::make_shared<bsl::vector<uint8_t> >(5))
    , d_exchange(bsl::make_shared<rmqt::Exchange>("test-exchange"))
    , d_tracing(bsl::make_shared<MockProducerTracing>())
    , d_factory(paramPicker(GetParam()))
    {
        d_topology.queues.push_back(d_queue);
        d_topology.exchanges.push_back(d_exchange);
        d_threadPool.start();

        EXPECT_CALL(d_eventLoop, postImpl(_))
            .WillRepeatedly(InvokeArgument<0>());
    }

    rmqt::Message newMessage()
    {
        return rmqt::Message(bsl::make_shared<bsl::vector<uint8_t> >());
    }

    bsl::shared_ptr<rmqa::ProducerImpl::Factory> paramPicker(ProducerType pt)
    {
        switch (pt) {
            case TRACING_PRODUCER: {
                bsl::shared_ptr<rmqp::ProducerTagger> tagger(
                    new rmqa::TracingTagger(
                        bsl::make_shared<rmqt::SimpleEndpoint>(
                            "example-hostname", "example-vhost"),
                        d_tracing));
                return bsl::make_shared<rmqa::ProducerImpl::Factory>(tagger);
            }
            default:
                return bsl::make_shared<rmqa::ProducerImpl::Factory>();
        }
    }
};

TEST_P(ProducerImplTests, ItsAlive)
{
    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));
}

TEST_P(ProducerImplTests, PublishToQueueCallsAmqpChannel)
{
    // Check producer::send(queue) invokes SendChannel::publishMessage correctly

    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    // Ensure we publish to an with the queue name as routing key
    EXPECT_CALL(*d_mockSendChannel, publishMessage(_, d_queue->name(), _));
    EXPECT_THAT(
        producer->send(d_message, d_queue->name(), d_callback, d_timeout),
        Eq(rmqp::Producer::SENDING));

    d_threadPool.drain();
}

TEST_P(ProducerImplTests, OversizeMessageIsSent)
{
    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        2, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    reviewViolationCount = 0;
    bsls::ReviewFailureHandlerGuard reviewGuard(&countReviewViolation);

    rmqt::Message oversizeMessage(bsl::make_shared<bsl::vector<uint8_t> >(
        rmqamqp::Framer::maxContentBodySize() + 1));
    EXPECT_CALL(*d_mockSendChannel, publishMessage(_, d_queue->name(), _))
        .Times(2);
    EXPECT_THAT(producer->trySend(oversizeMessage, d_queue->name(), d_callback),
                Eq(rmqp::Producer::SENDING));
    EXPECT_THAT(reviewViolationCount, Eq(expectedReviewViolations(1)));

    EXPECT_THAT(producer->trySend(d_message, d_queue->name(), d_callback),
                Eq(rmqp::Producer::SENDING));
    EXPECT_THAT(reviewViolationCount, Eq(expectedReviewViolations(1)));

    d_threadPool.drain();
}

TEST_P(ProducerImplTests, HeadersBeyondMaximumDepthAreSent)
{
    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        2, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    reviewViolationCount = 0;
    bsls::ReviewFailureHandlerGuard reviewGuard(&countReviewViolation);

    const int maxDepth = rmqamqpt::FieldValueUtil::maxNestingDepth();
    rmqt::Message tooDeep(bsl::make_shared<bsl::vector<uint8_t> >(5),
                          "",
                          rmqtestutil::makeNestedFieldTable(maxDepth + 1));
    EXPECT_CALL(*d_mockSendChannel, publishMessage(_, d_queue->name(), _))
        .Times(2);
    EXPECT_THAT(producer->trySend(tooDeep, d_queue->name(), d_callback),
                Eq(rmqp::Producer::SENDING));
    EXPECT_THAT(reviewViolationCount, Eq(expectedReviewViolations(1)));

    rmqt::Message atMaximum(bsl::make_shared<bsl::vector<uint8_t> >(5),
                            "",
                            rmqtestutil::makeNestedFieldTable(maxDepth));
    EXPECT_THAT(producer->trySend(atMaximum, d_queue->name(), d_callback),
                Eq(rmqp::Producer::SENDING));
    EXPECT_THAT(reviewViolationCount, Eq(expectedReviewViolations(1)));

    d_threadPool.drain();
}

TEST_P(ProducerImplTests, PublishToExchangeCallsAmqpChannel)
{
    // Check producer::send(queue) invokes SendChannel::publishMessage correctly

    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    // Ensure we publish with the correct exchange & routingKey & default
    // mandatory flag
    EXPECT_CALL(*d_mockSendChannel,
                publishMessage(_,
                               bsl::string("routingKey"),
                               rmqt::Mandatory::RETURN_UNROUTABLE));

    producer->send(d_message, "routingKey", d_callback, d_timeout);

    d_threadPool.drain();
}

TEST_P(ProducerImplTests, PublishNotMandatory)
{
    // Check producer::send sends the correct mandatory flag

    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    // Ensure we publish with the correct exchange & routingKey & default
    // mandatory flag
    EXPECT_CALL(*d_mockSendChannel,
                publishMessage(_,
                               bsl::string("routingKey"),
                               rmqt::Mandatory::DISCARD_UNROUTABLE));

    producer->send(d_message,
                   "routingKey",
                   rmqt::Mandatory::DISCARD_UNROUTABLE,
                   d_callback,
                   d_timeout);

    d_threadPool.drain();
}

TEST_P(ProducerImplTests, SendDoesNotShareHeaderTableWithCaller)
{
    // send is asynchronous, so the message handed to the channel must not
    // share a header table with the one the caller still owns

    bsl::shared_ptr<rmqt::FieldTable> callerHeaders(
        bsl::make_shared<rmqt::FieldTable>());
    callerHeaders->insert(
        bsl::make_pair(bsl::string("appheader"), bsl::string("before")));

    rmqt::Message message(bsl::make_shared<bsl::vector<uint8_t> >(5));
    message.properties().headers = callerHeaders;

    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    rmqt::Message published;
    EXPECT_CALL(*d_mockSendChannel,
                publishMessage(_, bsl::string("routingKey"), _))
        .WillOnce(SaveArg<0>(&published));

    producer->send(message, "routingKey", d_callback, d_timeout);
    d_threadPool.drain();

    // the caller carries on using the table it owns, as it is entitled to
    (*callerHeaders)["appheader"] = bsl::string("after");
    callerHeaders->insert(
        bsl::make_pair(bsl::string("extra"), bsl::string("value")));

    ASSERT_TRUE(published.headers());
    EXPECT_THAT(published.headers().get(), Ne(callerHeaders.get()));
    EXPECT_THAT(published.headers()->size(), Eq(1u));
    EXPECT_TRUE(published.headers()->find("appheader")->second ==
                rmqt::FieldValue(bsl::string("before")));
}

TEST_P(ProducerImplTests, DuplicateMessagesReturnDuplicate)
{
    // Ensure sending two msgs to a producer with the same GUID will return
    // DUPLICATE on the second call

    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        2, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    EXPECT_CALL(*d_mockSendChannel, publishMessage(_, _, _));
    EXPECT_THAT(
        producer->send(d_message, d_queue->name(), d_callback, d_timeout),
        Eq(rmqp::Producer::SENDING));

    // no confirm call in between - still outstanding

    EXPECT_THAT(
        producer->send(d_message, d_queue->name(), d_callback, d_timeout),
        Eq(rmqp::Producer::DUPLICATE));
}

class ProducerImplMaxOutstandingTests : public ProducerImplTests {
  public:
    ProducerImplMaxOutstandingTests()
    {
        EXPECT_CALL(*d_mockSendChannel, publishMessage(_, _, _))
            .WillRepeatedly(Return());

        EXPECT_CALL(*d_mockSendChannel, setCallback(_))
            .WillOnce(SaveArg<0>(&d_injectConfirm));
    }

    rmqamqp::SendChannel::MessageConfirmCallback d_injectConfirm;
};

TEST_P(ProducerImplMaxOutstandingTests, SequentialMessagesDoNotBlock)
{
    // Ensure sending two msgs to a producer with max oustanding of 1 does not
    // block if we confirm the first
    rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);

    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    {
        EXPECT_THAT(
            producer->send(d_message, d_queue->name(), d_callback, d_timeout),
            Eq(rmqp::Producer::SENDING));

        EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse))
            .WillOnce(Return());
        d_injectConfirm(d_message, d_queue->name(), confirmResponse);

        d_threadPool.drain();
    } // Push the expectation out of scope so we can expect it again

    d_threadPool.start();

    {
        EXPECT_THAT(
            producer->send(d_message, d_queue->name(), d_callback, d_timeout),
            Eq(rmqp::Producer::SENDING));

        EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse));
        d_injectConfirm(d_message, d_queue->name(), confirmResponse);

        d_threadPool.drain();
    }
}

TEST_P(ProducerImplMaxOutstandingTests, SequentialTrySendMessagesDoNotBlock)
{
    // Ensure sending two msgs to a producer with max oustanding of 1 does not
    // block if we confirm the first
    rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);

    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    {
        EXPECT_THAT(producer->trySend(d_message, d_queue->name(), d_callback),
                    Eq(rmqp::Producer::SENDING));

        EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse))
            .WillOnce(Return());
        d_injectConfirm(d_message, d_queue->name(), confirmResponse);

        d_threadPool.drain();
    } // Push the expectation out of scope so we can expect it again

    d_threadPool.start();

    {
        EXPECT_THAT(producer->trySend(d_message, d_queue->name(), d_callback),
                    Eq(rmqp::Producer::SENDING));

        EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse));
        d_injectConfirm(d_message, d_queue->name(), confirmResponse);

        d_threadPool.drain();
    }
}

TEST_P(ProducerImplMaxOutstandingTests, TrySendReachesLimit)
{
    rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);

    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    {
        EXPECT_THAT(producer->trySend(d_message, d_queue->name(), d_callback),
                    Eq(rmqp::Producer::SENDING));

        EXPECT_THAT(producer->trySend(d_message, d_queue->name(), d_callback),
                    Eq(rmqp::Producer::INFLIGHT_LIMIT));

        EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse))
            .WillOnce(Return());
        d_injectConfirm(d_message, d_queue->name(), confirmResponse);

        d_threadPool.drain();
    }

    d_threadPool.start();

    {
        EXPECT_THAT(producer->trySend(d_message, d_queue->name(), d_callback),
                    Eq(rmqp::Producer::SENDING));

        EXPECT_THAT(producer->trySend(d_message, d_queue->name(), d_callback),
                    Eq(rmqp::Producer::INFLIGHT_LIMIT));

        EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse));
        d_injectConfirm(d_message, d_queue->name(), confirmResponse);

        d_threadPool.drain();
    }
}

TEST_P(ProducerImplMaxOutstandingTests, InflightLimitTimesOutSecondSend)
{
    // Ensure sending two msgs to a producer with max oustanding of 1 does not
    // block if we confirm the first
    rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);

    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    d_timeout = bsls::TimeInterval(0, 50000000); // 50 milliseconds

    rmqt::Message msg1 = newMessage(), msg2 = newMessage(), msg3 = newMessage();
    {
        EXPECT_THAT(
            producer->send(
                msg1, d_queue->name(), d_callback, bsls::TimeInterval()),
            Eq(rmqp::Producer::SENDING));

        EXPECT_THAT(
            producer->send(msg2, d_queue->name(), d_callback, d_timeout),
            Eq(rmqp::Producer::TIMEOUT));

        EXPECT_CALL(*d_mockCallback, onConfirm(msg1, _, confirmResponse))
            .WillOnce(Return());
        d_injectConfirm(msg1, d_queue->name(), confirmResponse);
        d_threadPool.drain();
    } // Push the expectation out of scope so we can expect it again

    d_threadPool.start();

    {
        EXPECT_THAT(
            producer->send(
                msg2, d_queue->name(), d_callback, bsls::TimeInterval()),
            Eq(rmqp::Producer::SENDING));

        EXPECT_THAT(
            producer->send(msg3, d_queue->name(), d_callback, d_timeout),
            Eq(rmqp::Producer::TIMEOUT));

        EXPECT_CALL(*d_mockCallback, onConfirm(msg2, _, confirmResponse));
        d_injectConfirm(msg2, d_queue->name(), confirmResponse);

        EXPECT_THAT(
            producer->send(
                msg3, d_queue->name(), d_callback, bsls::TimeInterval()),
            Eq(rmqp::Producer::SENDING));

        d_threadPool.drain();
    }

    d_threadPool.start();

    {
        EXPECT_CALL(*d_mockCallback, onConfirm(msg3, _, confirmResponse));
        d_injectConfirm(msg3, d_queue->name(), confirmResponse);
        d_threadPool.drain();
    }
}

class ProducerImplConfirmTypeTests : public ProducerImplTests {
  public:
    bsl::shared_ptr<rmqa::ProducerImpl>
        d_producer; // shared_ptr to defer construction
    rmqamqp::SendChannel::MessageConfirmCallback d_injectConfirm;

    ProducerImplConfirmTypeTests()
    : d_producer()
    {
    }

    virtual void SetUp()
    {
        // Ensure we publish to an with the queue name as routing key
        EXPECT_CALL(*d_mockSendChannel, setCallback(_))
            .WillOnce(SaveArg<0>(&d_injectConfirm));
        d_producer =
            bsl::make_shared<rmqa::ProducerImpl>(1,
                                                 d_mockSendChannel,
                                                 bsl::ref(d_threadPool),
                                                 bsl::ref(d_eventLoop));

        EXPECT_CALL(*d_mockSendChannel, publishMessage(_, _, _));
        EXPECT_THAT(
            d_producer->send(d_message, d_queue->name(), d_callback, d_timeout),
            Eq(rmqp::Producer::SENDING));
    }

    bool waitForConfirms()
    {
        return d_producer->waitForConfirms(bsls::TimeInterval(0, 1)); // 1 ns
    }
};

TEST_P(ProducerImplConfirmTypeTests, SuccessfulConfirmCallsAccepted)
{
    rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);

    EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse));

    d_injectConfirm(d_message, d_queue->name(), confirmResponse);

    d_threadPool.drain();
}

TEST_P(ProducerImplConfirmTypeTests, RejectedConfirmCallsReturned)
{
    rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::REJECT);

    EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse));

    d_injectConfirm(d_message, d_queue->name(), confirmResponse);

    d_threadPool.drain();
}

TEST_P(ProducerImplConfirmTypeTests, CheckCallbackIsOnDifferentThread)
{
    // rmqa must call user back on different thread to the rmqamqp callback
    // Check the threadids to confirm

    uint64_t threadid = 0;
    rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);
    EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse))
        .WillOnce(Invoke(bdlf::BindUtil::bind(&rmqtestutil::saveThreadId,
                                              bsl::ref(threadid))));

    d_injectConfirm(d_message, d_queue->name(), confirmResponse);

    EXPECT_THAT(threadid, Ne(bslmt::ThreadUtil::selfIdAsInt()));

    d_threadPool.drain();
}

TEST_P(ProducerImplConfirmTypeTests, WaitForConfirmsSuccess)
{
    rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);
    EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse));
    d_injectConfirm(d_message, d_queue->name(), confirmResponse);

    d_threadPool.drain();

    ASSERT_TRUE(waitForConfirms());
}

TEST_P(ProducerImplConfirmTypeTests, WaitForConfirmsFails)
{
    d_threadPool.drain();

    ASSERT_FALSE(waitForConfirms());
}

TEST_P(ProducerImplConfirmTypeTests, MultipleWaitForConfirms)
{
    // Ensure calls to waitForConfirm are not destructive

    rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);

    ASSERT_FALSE(waitForConfirms());
    ASSERT_FALSE(waitForConfirms());

    EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse));
    d_injectConfirm(d_message, d_queue->name(), confirmResponse);

    d_threadPool.drain();

    ASSERT_TRUE(waitForConfirms());
    ASSERT_TRUE(waitForConfirms());
}

struct WaitForConfirmsJob {
    explicit WaitForConfirmsJob(rmqa::ProducerImpl& producer)
    : d_producer(producer)
    {
    }

    void operator()() { d_producer.waitForConfirms(); }

    rmqa::ProducerImpl& d_producer;
};

TEST_P(ProducerImplConfirmTypeTests, ConcurrentWaitForConfirms)
{
    // Ensure multiple calls to waitForConfirms do not break each other

    d_threadPool.enqueueJob(WaitForConfirmsJob(*d_producer));
    d_threadPool.enqueueJob(WaitForConfirmsJob(*d_producer));

    rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);
    EXPECT_CALL(*d_mockCallback, onConfirm(_, _, confirmResponse));
    d_injectConfirm(d_message, d_queue->name(), confirmResponse);

    d_threadPool.drain();
    d_threadPool.start();

    d_threadPool.enqueueJob(WaitForConfirmsJob(*d_producer));
    d_threadPool.enqueueJob(WaitForConfirmsJob(*d_producer));

    d_threadPool.drain();
}

class ConfirmCallbackCheckUseCount {
  public:
    ConfirmCallbackCheckUseCount(const bsl::shared_ptr<int>& counter)
    : d_counter(counter)
    {
    }

    void operator()(const rmqt::Message&,
                    const bsl::string&,
                    const rmqt::ConfirmResponse&)
    {
        *d_counter = d_counter.use_count();
    }

    bsl::shared_ptr<int> d_counter;
};

class ProducerImplCallbackLifetimeTests
: public ProducerImplMaxOutstandingTests {};

TEST_P(ProducerImplCallbackLifetimeTests, CallbackStaysAlive)
{
    // Ensure a callbacks are kept alive for the duration of the call

    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        2, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    bsl::shared_ptr<int> counter = bsl::make_shared<int>(0);

    EXPECT_CALL(*d_mockSendChannel, publishMessage(_, _, _));
    EXPECT_THAT(producer->send(d_message,
                               d_queue->name(),
                               ConfirmCallbackCheckUseCount(counter),
                               d_timeout),
                Eq(rmqp::Producer::SENDING));

    // On injectConfirm - ensure a shared_ptr bound to callback has a use_count
    //     of 2 or more:
    // 1. Held by this function
    // 2. Held by the producer internals.

    const rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);
    d_injectConfirm(d_message, d_queue->name(), confirmResponse);

    EXPECT_TRUE(producer->waitForConfirms());

    EXPECT_THAT(*counter, Eq(2));
}

TEST_P(ProducerImplCallbackLifetimeTests, CallbackCancelledOnTimeout)
{
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        2, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    bsl::shared_ptr<int> counter = bsl::make_shared<int>(0);

    EXPECT_CALL(*d_mockSendChannel, publishMessage(_, _, _));
    EXPECT_THAT(producer->send(d_message,
                               d_queue->name(),
                               ConfirmCallbackCheckUseCount(counter),
                               d_timeout),
                Eq(rmqp::Producer::SENDING));

    bsls::TimeInterval currTime =
        bsls::SystemTime::now(bsls::SystemClockType::e_REALTIME);
    bsls::TimeInterval timeout(0, 1000 * 1000 * 100); // 100 ms
    EXPECT_FALSE(producer->waitForConfirms(timeout));
    bsls::TimeInterval diff =
        bsls::SystemTime::now(bsls::SystemClockType::e_REALTIME) - currTime;
    // Relax the expectation of sleep length a bit
    EXPECT_GE(diff.totalMilliseconds(), timeout.totalMilliseconds() * 0.9);

    EXPECT_THAT(*counter, Eq(0));
}

class ProducerImplUpdateTopology : public ProducerImplTests {};

TEST_P(ProducerImplUpdateTopology, UpdateCallback)
{
    bsl::shared_ptr<rmqtestutil::MockUpdateSendChannel> mockUpdateSendChannel =
        bsl::make_shared<rmqtestutil::MockUpdateSendChannel>();
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        2, d_exchange, mockUpdateSendChannel, d_threadPool, d_eventLoop));

    bsl::shared_ptr<rmqt::Exchange> exchangePtr =
        bsl::make_shared<rmqt::Exchange>("exchange");
    bsl::shared_ptr<rmqt::Queue> queuePtr =
        bsl::make_shared<rmqt::Queue>("queue");
    bsl::shared_ptr<rmqt::QueueBinding> queueBindingPtr =
        bsl::make_shared<rmqt::QueueBinding>(exchangePtr, queuePtr, "bindKey");
    rmqt::TopologyUpdate topologyUpdate;
    topologyUpdate.updates.push_back(
        rmqt::TopologyUpdate::SupportedUpdate(queueBindingPtr));
    EXPECT_CALL(d_eventLoop, postImpl(_)).Times(3);
    rmqt::Future<> future = producer->updateTopologyAsync(topologyUpdate);

    rmqamqp::Message message;
    message = rmqamqpt::Method(rmqamqpt::QueueMethod(rmqamqpt::QueueBindOk()));
    d_eventLoop.post(
        bdlf::BindUtil::bind(&rmqamqp::SendChannel::processReceived,
                             mockUpdateSendChannel,
                             bsl::ref(message)));
    EXPECT_TRUE(future.blockResult());
}

TEST_P(ProducerImplUpdateTopology, BindUnbind)
{
    bsl::shared_ptr<rmqtestutil::MockUpdateSendChannel> mockUpdateSendChannel =
        bsl::make_shared<rmqtestutil::MockUpdateSendChannel>();
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        2, d_exchange, mockUpdateSendChannel, d_threadPool, d_eventLoop));

    bsl::shared_ptr<rmqt::Exchange> exchangePtr =
        bsl::make_shared<rmqt::Exchange>("exchange");
    bsl::shared_ptr<rmqt::Queue> queuePtr =
        bsl::make_shared<rmqt::Queue>("queue");
    bsl::shared_ptr<rmqt::QueueBinding> queueBindingPtr =
        bsl::make_shared<rmqt::QueueBinding>(exchangePtr, queuePtr, "bindKey");
    rmqt::TopologyUpdate topologyUpdate;
    topologyUpdate.updates.push_back(
        rmqt::TopologyUpdate::SupportedUpdate(queueBindingPtr));

    bsl::shared_ptr<rmqt::QueueUnbinding> queueUnbindingPtr =
        bsl::make_shared<rmqt::QueueUnbinding>(
            exchangePtr, queuePtr, "bindKey");
    topologyUpdate.updates.push_back(
        rmqt::TopologyUpdate::SupportedUpdate(queueUnbindingPtr));

    EXPECT_CALL(d_eventLoop, postImpl(_)).Times(4);
    rmqt::Future<> future = producer->updateTopologyAsync(topologyUpdate);

    rmqamqp::Message bindOk;
    bindOk = rmqamqpt::Method(rmqamqpt::QueueMethod(rmqamqpt::QueueBindOk()));
    d_eventLoop.post(
        bdlf::BindUtil::bind(&rmqamqp::SendChannel::processReceived,
                             mockUpdateSendChannel,
                             bsl::ref(bindOk)));
    EXPECT_FALSE(future.tryResult());

    rmqamqp::Message unbindOk;
    unbindOk =
        rmqamqpt::Method(rmqamqpt::QueueMethod(rmqamqpt::QueueUnbindOk()));
    d_eventLoop.post(
        bdlf::BindUtil::bind(&rmqamqp::SendChannel::processReceived,
                             mockUpdateSendChannel,
                             bsl::ref(unbindOk)));
    EXPECT_TRUE(future.blockResult());
}

TEST_P(ProducerImplUpdateTopology, UpdateCallbackFromTwoThreadsAtOnce)
{
    bsl::shared_ptr<rmqtestutil::MockUpdateSendChannel> mockUpdateSendChannel =
        bsl::make_shared<rmqtestutil::MockUpdateSendChannel>();
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        2, d_exchange, mockUpdateSendChannel, d_threadPool, d_eventLoop));

    bsl::shared_ptr<rmqt::Exchange> exchangePtr =
        bsl::make_shared<rmqt::Exchange>("exchange");
    bsl::shared_ptr<rmqt::Queue> queuePtr =
        bsl::make_shared<rmqt::Queue>("queue");
    bsl::shared_ptr<rmqt::QueueBinding> queueBindingPtr =
        bsl::make_shared<rmqt::QueueBinding>(exchangePtr, queuePtr, "bindKey");
    rmqt::TopologyUpdate topologyUpdate;
    topologyUpdate.updates.push_back(
        rmqt::TopologyUpdate::SupportedUpdate(queueBindingPtr));
    EXPECT_CALL(d_eventLoop, postImpl(_)).Times(2);
    rmqt::Future<> future1 = producer->updateTopologyAsync(topologyUpdate);
    rmqt::Future<> future2 = producer->updateTopologyAsync(topologyUpdate);
    Mock::VerifyAndClearExpectations(&d_eventLoop);

    EXPECT_CALL(d_eventLoop, postImpl(_)).Times(3);
    rmqamqp::Message bindOk;
    bindOk = rmqamqpt::Method(rmqamqpt::QueueMethod(rmqamqpt::QueueBindOk()));
    d_eventLoop.post(
        bdlf::BindUtil::bind(&rmqamqp::SendChannel::processReceived,
                             mockUpdateSendChannel,
                             bsl::ref(bindOk)));
    EXPECT_TRUE(future1.blockResult());
    EXPECT_FALSE(future2.tryResult());
    d_eventLoop.post(
        bdlf::BindUtil::bind(&rmqamqp::SendChannel::processReceived,
                             mockUpdateSendChannel,
                             bsl::ref(bindOk)));
    EXPECT_TRUE(future2.blockResult());
}

static void sendAndExpectSending(bsl::shared_ptr<rmqa::ProducerImpl>* producer,
                                 rmqt::Message* msg,
                                 bsl::shared_ptr<rmqt::Queue>* queue,
                                 rmqp::Producer::ConfirmationCallback* callback,
                                 bsls::TimeInterval* timeout)
{
    EXPECT_THAT((*producer)->send(*msg, (*queue)->name(), *callback, *timeout),
                Eq(rmqp::Producer::SENDING));
}

TEST_P(ProducerImplMaxOutstandingTests, SendFromConfirmCallbackDoesNotDeadlock)
{
    // Regression: calling send() from within a ConfirmationCallback must not
    // deadlock even when maxOutstandingConfirms is 1.  Before the fix the
    // callback was invoked while the internal mutex was held, so re-entering
    // send() (which acquires the same mutex) would deadlock.

    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    rmqt::Message msg1 = newMessage();
    rmqt::Message msg2 = newMessage();
    const rmqt::ConfirmResponse ack(rmqt::ConfirmResponse::ACK);

    // Send the first message — this should succeed immediately.
    EXPECT_THAT(producer->send(msg1, d_queue->name(), d_callback, d_timeout),
                Eq(rmqp::Producer::SENDING));

    // When msg1 is confirmed, send msg2 from inside the callback.  The
    // outstanding slot freed by msg1's confirm must be available before the
    // callback executes, otherwise send() would block forever (deadlock with
    // the old code).
    EXPECT_CALL(*d_mockCallback, onConfirm(msg1, _, ack))
        .WillOnce(InvokeWithoutArgs(bdlf::BindUtil::bind(&sendAndExpectSending,
                                                         &producer,
                                                         &msg2,
                                                         &d_queue,
                                                         &d_callback,
                                                         &d_timeout)));

    d_injectConfirm(msg1, d_queue->name(), ack);
    d_threadPool.drain();

    d_threadPool.start();

    // Now confirm msg2 to leave the producer in a clean state.
    EXPECT_CALL(*d_mockCallback, onConfirm(msg2, _, ack));
    d_injectConfirm(msg2, d_queue->name(), ack);
    d_threadPool.drain();
}

class TracingTaggerTests : public ProducerImplMaxOutstandingTests {
  public:
};

MATCHER_P(MessagePropertiesMatch, expected, "")
{
    return arg.properties() == expected;
}

TEST_P(TracingTaggerTests, SendConfirmCallsTracing)
{
    // GIVEN
    bsl::shared_ptr<MockProducerTracing::MockContext> tracingContext(
        bsl::make_shared<MockProducerTracing::MockContext>());
    rmqt::Properties specialProperties = d_message.properties();
    specialProperties.headers          = bsl::make_shared<rmqt::FieldTable>();
    specialProperties.headers->insert(
        bsl::make_pair(bsl::string("special"), bsl::string("property")));

    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    EXPECT_CALL(*d_mockSendChannel,
                publishMessage(MessagePropertiesMatch(specialProperties),
                               bsl::string("routingKey"),
                               _));
    EXPECT_CALL(
        *d_tracing,
        createAndTag(
            _, bsl::string("routingKey"), bsl::string("test-exchange"), _))
        .WillOnce(
            DoAll(SetArgPointee<0>(specialProperties), Return(tracingContext)));
    // WHEN
    producer->send(d_message, "routingKey", d_callback, d_timeout);

    const rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);

    EXPECT_CALL(*tracingContext, response(confirmResponse)).WillOnce(Return());

    d_injectConfirm(d_message, d_exchange->name(), confirmResponse);

    d_threadPool.drain();
}

TEST_P(TracingTaggerTests, SendWithMandatoryFlagConfirmCallsTracing)
{
    // Regression. Tracing used to be a ProducerImpl subclass overriding each
    // send() separately, and this overload was missed, so publishing with an
    // explicit mandatory flag silently bypassed tracing. The tagger is reached
    // from one place now, but keep the coverage.

    // GIVEN
    bsl::shared_ptr<MockProducerTracing::MockContext> tracingContext(
        bsl::make_shared<MockProducerTracing::MockContext>());
    rmqt::Properties specialProperties = d_message.properties();
    specialProperties.headers          = bsl::make_shared<rmqt::FieldTable>();
    specialProperties.headers->insert(
        bsl::make_pair(bsl::string("special"), bsl::string("property")));

    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    // The tagged message must be published, and the caller-supplied mandatory
    // flag must be forwarded unchanged to the channel.
    EXPECT_CALL(*d_mockSendChannel,
                publishMessage(MessagePropertiesMatch(specialProperties),
                               bsl::string("routingKey"),
                               rmqt::Mandatory::DISCARD_UNROUTABLE));
    EXPECT_CALL(
        *d_tracing,
        createAndTag(
            _, bsl::string("routingKey"), bsl::string("test-exchange"), _))
        .WillOnce(
            DoAll(SetArgPointee<0>(specialProperties), Return(tracingContext)));
    // WHEN
    producer->send(d_message,
                   "routingKey",
                   rmqt::Mandatory::DISCARD_UNROUTABLE,
                   d_callback,
                   d_timeout);

    const rmqt::ConfirmResponse confirmResponse(rmqt::ConfirmResponse::ACK);

    EXPECT_CALL(*tracingContext, response(confirmResponse)).WillOnce(Return());

    d_injectConfirm(d_message, d_exchange->name(), confirmResponse);

    d_threadPool.drain();
}

TEST_P(TracingTaggerTests, TracingDoesNotMutateCallerHeaders)
{
    // tracing hooks inject into the headers in place, so they must be handed
    // a table the library owns rather than the caller's

    bsl::shared_ptr<rmqt::FieldTable> callerHeaders(
        bsl::make_shared<rmqt::FieldTable>());
    callerHeaders->insert(
        bsl::make_pair(bsl::string("appheader"), bsl::string("value")));

    rmqt::Message message(bsl::make_shared<bsl::vector<uint8_t> >(5));
    message.properties().headers = callerHeaders;

    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    rmqt::Message published;
    EXPECT_CALL(*d_mockSendChannel,
                publishMessage(_, bsl::string("routingKey"), _))
        .WillOnce(SaveArg<0>(&published));
    // Invoke() is required, the gmock on some of our platforms has no
    // implicit conversion from a function pointer to an Action
    EXPECT_CALL(*d_tracing, createAndTag(_, _, _, _))
        .WillOnce(Invoke(&tagWithHeader));

    producer->send(message, "routingKey", d_callback, d_timeout);
    d_threadPool.drain();

    ASSERT_TRUE(published.headers());
    EXPECT_THAT(published.headers()->count(k_INJECTED_KEY), Eq(1u));

    EXPECT_THAT(callerHeaders->count(k_INJECTED_KEY), Eq(0u));
    EXPECT_THAT(callerHeaders->size(), Eq(1u));
}

namespace {
/// Marks every message as transformed, so the producer records it in the
/// ordering header
class NoopTransformer : public rmqp::MessageTransformer {
  public:
    explicit NoopTransformer(const bsl::string& name)
    : d_name(name)
    {
    }

    rmqt::Result<bool> transform(bsl::shared_ptr<bsl::vector<uint8_t> >&,
                                 rmqt::Properties&) BSLS_KEYWORD_OVERRIDE
    {
        return rmqt::Result<bool>(bsl::make_shared<bool>(true));
    }

    rmqt::Result<> inverseTransform(bsl::shared_ptr<bsl::vector<uint8_t> >&,
                                    rmqt::Properties&) BSLS_KEYWORD_OVERRIDE
    {
        return rmqt::Result<>();
    }

    bsl::string name() const BSLS_KEYWORD_OVERRIDE { return d_name; }

  private:
    bsl::string d_name;
};

/// A transformer which declines to do anything, so it must NOT appear in the
/// ordering header
class SkippingTransformer : public NoopTransformer {
  public:
    explicit SkippingTransformer(const bsl::string& name)
    : NoopTransformer(name)
    {
    }

    rmqt::Result<bool> transform(bsl::shared_ptr<bsl::vector<uint8_t> >&,
                                 rmqt::Properties&) BSLS_KEYWORD_OVERRIDE
    {
        return rmqt::Result<bool>(bsl::make_shared<bool>(false));
    }
};

bsl::string headerString(const rmqt::Properties& props, const bsl::string& key)
{
    if (!props.headers) {
        return "<no headers>";
    }
    rmqt::FieldTable::const_iterator it = props.headers->find(key);
    if (it == props.headers->end()) {
        return "<absent>";
    }
    if (!it->second.is<bsl::string>()) {
        return "<not a string>";
    }
    return it->second.the<bsl::string>();
}
} // namespace

TEST_P(ProducerImplTests, TransformOrderHeaderRecordsApplicationOrder)
{
    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    producer->addTransformer(bsl::make_shared<NoopTransformer>("first"));
    producer->addTransformer(bsl::make_shared<NoopTransformer>("second"));

    rmqt::Message published;
    EXPECT_CALL(*d_mockSendChannel, publishMessage(_, _, _))
        .WillOnce(SaveArg<0>(&published));

    producer->send(d_message, "routingKey", d_callback, d_timeout);
    d_threadPool.drain();

    const rmqt::Properties& props = published.properties();
    EXPECT_THAT(headerString(props, rmqp::TransformHeader::k_ORDER),
                Eq("first,second"));
    // Per-transformation markers are published alongside the ordering header
    ASSERT_TRUE(props.headers);
    EXPECT_THAT(props.headers->count("sdk.transform.first"), Eq(1u));
    EXPECT_THAT(props.headers->count("sdk.transform.second"), Eq(1u));
}

TEST_P(ProducerImplTests, TransformOrderHeaderOmitsSkippedTransformations)
{
    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    producer->addTransformer(bsl::make_shared<SkippingTransformer>("skipped"));
    producer->addTransformer(bsl::make_shared<NoopTransformer>("applied"));

    rmqt::Message published;
    EXPECT_CALL(*d_mockSendChannel, publishMessage(_, _, _))
        .WillOnce(SaveArg<0>(&published));

    producer->send(d_message, "routingKey", d_callback, d_timeout);
    d_threadPool.drain();

    const rmqt::Properties& props = published.properties();
    EXPECT_THAT(headerString(props, rmqp::TransformHeader::k_ORDER),
                Eq("applied"));
    ASSERT_TRUE(props.headers);
    EXPECT_THAT(props.headers->count("sdk.transform.skipped"), Eq(0u));
}

TEST_P(ProducerImplTests, NoTransformOrderHeaderWhenNothingApplied)
{
    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    producer->addTransformer(bsl::make_shared<SkippingTransformer>("skipped"));

    rmqt::Message published;
    EXPECT_CALL(*d_mockSendChannel, publishMessage(_, _, _))
        .WillOnce(SaveArg<0>(&published));

    producer->send(d_message, "routingKey", d_callback, d_timeout);
    d_threadPool.drain();

    EXPECT_THAT(
        headerString(published.properties(), rmqp::TransformHeader::k_ORDER),
        Eq("<absent>"));
}

TEST_P(ProducerImplTests, InvalidTransformersAreNotAdded)
{
    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    producer->addTransformer(bsl::make_shared<NoopTransformer>("first"));
    producer->addTransformer(bsl::make_shared<NoopTransformer>(""));
    producer->addTransformer(bsl::make_shared<NoopTransformer>("a,b"));
    producer->addTransformer(bsl::make_shared<NoopTransformer>("first"));
    producer->addTransformer(bsl::make_shared<NoopTransformer>("a.b"));
    producer->addTransformer(
        bsl::make_shared<NoopTransformer>(bsl::string(242, 'a')));
    producer->addTransformer(bsl::make_shared<NoopTransformer>("second"));

    rmqt::Message published;
    EXPECT_CALL(*d_mockSendChannel, publishMessage(_, _, _))
        .WillOnce(SaveArg<0>(&published));

    producer->send(d_message, "routingKey", d_callback, d_timeout);
    d_threadPool.drain();

    EXPECT_THAT(
        headerString(published.properties(), rmqp::TransformHeader::k_ORDER),
        Eq("first,second"));
}

namespace {
/// `BSLS_ASSERTTEST_ASSERT_{PASS,FAIL}` report their outcome by calling
/// `ASSERT(bool)`. Route that into a gtest expectation.
void ASSERT(bool result) { EXPECT_TRUE(result); }
} // namespace

TEST_P(ProducerImplTests, NullTransformerIsRejected)
{
    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));
    bsls::AssertTestHandlerGuard guard;

    BSLS_ASSERTTEST_ASSERT_FAIL(
        producer->addTransformer(bsl::shared_ptr<rmqp::MessageTransformer>()));
}

#ifdef RMQCPP_ENABLE_COMPRESSION
TEST_P(ProducerImplTests, CompressedMessageCarriesTransformHeaders)
{
    EXPECT_CALL(*d_mockSendChannel, setCallback(_));
    bsl::shared_ptr<rmqa::ProducerImpl> producer(d_factory->create(
        1, d_exchange, d_mockSendChannel, d_threadPool, d_eventLoop));

    producer->addTransformer(rmqa::CompressionTransformer::create().value());

    // Compression headers set by the application are replaced
    const bsl::string payload(16 * 1024, 'x');
    rmqt::Properties props;
    props.headers = bsl::make_shared<rmqt::FieldTable>();
    (*props.headers)["sdk.transform.compression.size"] =
        rmqt::FieldValue(static_cast<int64_t>(5));
    rmqt::Message message(bsl::make_shared<bsl::vector<uint8_t> >(
                              payload.cbegin(), payload.cend()),
                          props);

    rmqt::Message published;
    EXPECT_CALL(*d_mockSendChannel, publishMessage(_, _, _))
        .WillOnce(SaveArg<0>(&published));

    producer->send(message, "routingKey", d_callback, d_timeout);
    d_threadPool.drain();

    const rmqt::Properties& publishedProps = published.properties();
    EXPECT_THAT(published.payloadSize(), Lt(payload.size()));
    EXPECT_THAT(headerString(publishedProps, rmqp::TransformHeader::k_ORDER),
                Eq("compression"));
    EXPECT_THAT(headerString(publishedProps, "sdk.transform.compression"),
                Eq("ok"));
    EXPECT_THAT(headerString(publishedProps, "sdk.transform.compression.alg"),
                Eq("zstd"));
    ASSERT_TRUE(publishedProps.headers);
    EXPECT_THAT((*publishedProps.headers)["sdk.transform.compression.size"]
                    .the<int64_t>(),
                Eq(static_cast<int64_t>(payload.size())));
}
#endif

RMQTESTUTIL_TESTSUITE_P(AllMembers,
                        ProducerImplTests,
                        Values(PRODUCER, TRACING_PRODUCER),
                        ProducerImplTests::PrintParamName());
RMQTESTUTIL_TESTSUITE_P(AllMembers,
                        ProducerImplConfirmTypeTests,
                        Values(PRODUCER, TRACING_PRODUCER),
                        ProducerImplTests::PrintParamName());
RMQTESTUTIL_TESTSUITE_P(AllMembers,
                        ProducerImplCallbackLifetimeTests,
                        Values(PRODUCER, TRACING_PRODUCER),
                        ProducerImplTests::PrintParamName());
RMQTESTUTIL_TESTSUITE_P(AllMembers,
                        ProducerImplMaxOutstandingTests,
                        Values(PRODUCER, TRACING_PRODUCER),
                        ProducerImplTests::PrintParamName());
RMQTESTUTIL_TESTSUITE_P(AllMembers,
                        ProducerImplUpdateTopology,
                        Values(PRODUCER, TRACING_PRODUCER),
                        ProducerImplTests::PrintParamName());
RMQTESTUTIL_TESTSUITE_P(AllMembers,
                        TracingTaggerTests,
                        Values(TRACING_PRODUCER),
                        ProducerImplTests::PrintParamName());
