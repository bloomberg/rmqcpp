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

#include <rmqa_consumerimpl.h>
#include <rmqa_tracingconsumerimpl.h>

#include <rmqa_messageguard.h>

#include <rmqp_consumertracing.h>
#include <rmqp_messagetransformer.h>

#include <rmqtestutil_mockchannel.t.h>
#include <rmqtestutil_mockeventloop.t.h>
#include <rmqtestutil_savethreadid.h>
#include <rmqtestutil_testsuite.t.h>

#include <rmqt_consumerackbatch.h>
#include <rmqt_envelope.h>
#include <rmqt_queue.h>
#include <rmqt_simpleendpoint.h>

#include <bdlf_bind.h>
#include <bslmt_lockguard.h>
#include <bslmt_mutex.h>
#include <bslmt_threadutil.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <bsl_map.h>
#include <bsl_memory.h>
#include <bsl_vector.h>

using namespace BloombergLP;
using namespace ::testing;
using namespace bdlf::PlaceHolders;

namespace {
BALL_LOG_SET_NAMESPACE_CATEGORY("RMQA.CONSUMERIMPL.T")

class ConsumerCallback {
  public:
    virtual void onMessage(rmqp::MessageGuard&) = 0;
};

class MockConsumerCallback : public ConsumerCallback {
  public:
    MOCK_METHOD1(onMessage, void(rmqp::MessageGuard&));
};

class MockConsumerTracing : public rmqp::ConsumerTracing {
  public:
    struct MockContext : rmqp::ConsumerTracing::Context {};
    MockConsumerTracing()
    {
        ON_CALL(*this, create(_, _, _))
            .WillByDefault(Return(bsl::make_shared<MockContext>()));
    }

    MOCK_CONST_METHOD3(
        create,
        bsl::shared_ptr<Context>(
            const rmqp::MessageGuard& messageGuard,
            const bsl::string& queueName,
            const bsl::shared_ptr<const rmqt::Endpoint>& endpoint));
};
enum ConsumerType { CONSUMER, TRACING_CONSUMER };

struct MessageHolder : public rmqamqp::Message {
    // This 'class' exists to allow a 'Message' to moved around as copies
    // within bdlf::BindUtil::bind.  'bind' attempts to move arguments within
    // it.  'Message' is a variant containing classes containing variants, and
    // some of those classes don't have a normal set of copy / move c'tors, but
    // rather a 'template <class T> Ctor(const T&)' c'tors, which get totally
    // confused if a moved object is passed to them.  By containing 'Message'
    // in 'MessageHolder' and not providing a move c'tor, we ensure that the
    // base class is just copied and never moved around, which it can cope
    // with.

    // CREATORS
    MessageHolder(const rmqamqp::Message& message)
    : rmqamqp::Message(message)
    {
    }

    MessageHolder(const MessageHolder& original)
    : rmqamqp::Message(*static_cast<const rmqamqp::Message*>(&original))
    {
    }
};

ACTION(CallAckOnMessageGuard) { arg0.ack(); }
ACTION(ExecuteItem) { arg0(); }

/// Record the transform state and payload delivered, leaving the guard
/// unresolved
ACTION_P2(RecordDelivery, transformState, payload)
{
    *transformState = arg0.envelope().transformState();
    payload->assign(arg0.message().payload(),
                    arg0.message().payload() + arg0.message().payloadSize());
}

/// Record the transform state delivered against the first payload byte and
/// ack
ACTION_P2(RecordStateByPayload, mutex, states)
{
    bslmt::LockGuard<bslmt::Mutex> guard(mutex);
    (*states)[arg0.message().payload()[0]] = arg0.envelope().transformState();
    arg0.ack();
}

/// Record the transform state delivered and ack
ACTION_P(RecordStateAndAck, transformState)
{
    *transformState = arg0.envelope().transformState();
    arg0.ack();
}

/// Pop the single ack the consumer queued, returning its type
bool popSingleAck(rmqt::ConsumerAckQueue& queue, rmqt::ConsumerAck::Type* type)
{
    bsl::shared_ptr<rmqt::ConsumerAckBatch> batch;
    if (queue.tryPopFront(&batch) != 0) {
        return false;
    }
    bsl::vector<rmqt::ConsumerAck>& acks = batch->lock();
    if (acks.size() != 1) {
        return false;
    }
    *type = acks[0].type();
    return true;
}

/// Appends `tag` to the payload and strips it again on the way back,
/// recording the order transformations were undone in
class TaggingTransformer : public rmqp::MessageTransformer {
  public:
    TaggingTransformer(const bsl::string& name,
                       char tag,
                       bsl::vector<char>* inverseOrder)
    : d_name(name)
    , d_tag(tag)
    , d_inverseOrder(inverseOrder)
    , d_failInverse(false)
    {
    }

    void failInverse() { d_failInverse = true; }

    rmqt::Result<bool> transform(bsl::shared_ptr<bsl::vector<uint8_t> >& data,
                                 rmqt::Properties&) BSLS_KEYWORD_OVERRIDE
    {
        data->push_back(static_cast<uint8_t>(d_tag));
        return rmqt::Result<bool>(bsl::make_shared<bool>(true));
    }

    rmqt::Result<>
    inverseTransform(bsl::shared_ptr<bsl::vector<uint8_t> >& data,
                     rmqt::Properties&) BSLS_KEYWORD_OVERRIDE
    {
        if (d_failInverse) {
            return rmqt::Result<>("deliberate failure");
        }
        if (data->empty() || data->back() != static_cast<uint8_t>(d_tag)) {
            return rmqt::Result<>("inverted out of order");
        }
        data->pop_back();
        d_inverseOrder->push_back(d_tag);
        return rmqt::Result<>();
    }

    bsl::string name() const BSLS_KEYWORD_OVERRIDE { return d_name; }

  private:
    bsl::string d_name;
    char d_tag;
    bsl::vector<char>* d_inverseOrder;
    bool d_failInverse;
};

/// Build the properties a producer publishes having applied `names` in that
/// order, with or without the rmqp::TransformHeader::k_ORDER header
rmqt::Properties transformedProperties(const bsl::vector<bsl::string>& names,
                                       bool withOrderHeader)
{
    rmqt::Properties props;
    props.headers = bsl::make_shared<rmqt::FieldTable>();

    bsl::string order;
    for (size_t i = 0; i < names.size(); ++i) {
        (*props.headers)[rmqp::TransformHeader::markerHeader(names[i])] =
            rmqt::FieldValue(bsl::string("ok"));
        if (i != 0) {
            order += rmqp::TransformHeader::k_SEPARATOR;
        }
        order += names[i];
    }

    if (withOrderHeader) {
        (*props.headers)[rmqp::TransformHeader::k_ORDER] =
            rmqt::FieldValue(order);
    }
    return props;
}
} // namespace

class ConsumerImplTests : public TestWithParam<ConsumerType> {
  public:
    struct PrintParamName {
        template <class ParamType>
        bsl::string operator()(const TestParamInfo<ParamType>& info) const
        {
            switch (info.param) {
                case TRACING_CONSUMER:
                    return "TracingConsumer";
                default:
                    return "Consumer";
            }
        }
    };

  protected:
    rmqt::QueueHandle d_queue;
    bsl::string d_consumerTag;
    bdlmt::ThreadPool d_threadPool;
    rmqtestutil::MockEventLoop d_eventLoop;
    bsl::shared_ptr<rmqt::ConsumerAckQueue> d_ackQueue;
    bsl::shared_ptr<rmqtestutil::MockReceiveChannel> d_channel;

    MockConsumerCallback d_mockCallback;
    bsl::shared_ptr<rmqp::Consumer::ConsumerFunc> d_callback;
    bsl::shared_ptr<MockConsumerTracing> d_tracing;
    bsl::shared_ptr<rmqa::ConsumerImpl::Factory> d_factory;
    bsl::vector<bsl::shared_ptr<rmqp::MessageTransformer> > d_transformers;

    ConsumerImplTests()
    : d_queue(bsl::make_shared<rmqt::Queue>("test"))
    , d_consumerTag("test consumer")
    , d_threadPool(bslmt::ThreadAttributes(), 0, 5, 5)
    , d_eventLoop()
    , d_ackQueue(bsl::make_shared<rmqt::ConsumerAckQueue>())
    , d_channel(bsl::make_shared<rmqtestutil::MockReceiveChannel>(d_ackQueue))
    , d_mockCallback()
    , d_callback(bsl::make_shared<rmqp::Consumer::ConsumerFunc>(
          bdlf::BindUtil::bind(&ConsumerCallback::onMessage,
                               &d_mockCallback,
                               _1)))
    , d_tracing(bsl::make_shared<MockConsumerTracing>())
    , d_factory(paramPicker(GetParam()))
    , d_transformers(bsl::vector<bsl::shared_ptr<rmqp::MessageTransformer> >())
    {
        d_threadPool.start();
        ON_CALL(d_eventLoop, postImpl(_)).WillByDefault(ExecuteItem());
    }
    bsl::shared_ptr<rmqa::ConsumerImpl::Factory> paramPicker(ConsumerType ct)
    {
        switch (ct) {
            case TRACING_CONSUMER:
                return bsl::make_shared<rmqa::TracingConsumerImpl::Factory>(
                    bsl::make_shared<rmqt::SimpleEndpoint>("example-hostname",
                                                           "example-vhost"),
                    d_tracing);
            default:
                return bsl::make_shared<rmqa::ConsumerImpl::Factory>();
        }
    }
};

TEST_P(ConsumerImplTests, ItsAlive)
{
    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
}

TEST_P(ConsumerImplTests, MessageTriggersClientCallback)
{
    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(5);

    rmqt::Message message(data);

    uint64_t threadid = 0;

    EXPECT_CALL(d_mockCallback, onMessage(_))
        .WillOnce(Invoke(bdlf::BindUtil::bind(&rmqtestutil::saveThreadId,
                                              bsl::ref(threadid))));

    injectMessage(
        message,
        rmqt::Envelope(0, 0, "consumerTag", "exchange", "routing-key", false));

    d_threadPool.stop();
    bsl::string threadName;
    bslmt::ThreadUtil::getThreadName(&threadName);

    BALL_LOG_INFO << "Main Thread name: " << threadName;

    EXPECT_THAT(threadid, Ne(bslmt::ThreadUtil::selfIdAsInt()));
}

TEST_P(ConsumerImplTests, MessageTriggersChannelAck)
{
    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(5);
    bsl::shared_ptr<MockConsumerTracing::MockContext> tracingContext(
        bsl::make_shared<MockConsumerTracing::MockContext>());
    {
        rmqt::Message message(data);
        if (GetParam() == TRACING_CONSUMER) {
            EXPECT_CALL(*d_tracing, create(_, _, _))
                .WillOnce(Return(tracingContext));
        }
        EXPECT_CALL(d_mockCallback, onMessage(_))
            .WillOnce(CallAckOnMessageGuard());

        EXPECT_CALL(*d_channel, consumeAckBatchFromQueue());

        injectMessage(
            message,
            rmqt::Envelope(
                0, 0, "consumerTag", "exchange", "routing-key", false));
    }

    d_threadPool.stop();
}

TEST_P(ConsumerImplTests, Cancel)
{
    rmqt::Future<>::Pair fakeyCancelFuture = rmqt::Future<>::make();

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);

    EXPECT_CALL(*d_channel, cancel())
        .WillOnce(Return(fakeyCancelFuture.second));
    rmqt::Future<> future = consumer->cancel();
    bool result           = future.tryResult();
    EXPECT_THAT(result, Eq(false));
    fakeyCancelFuture.first(rmqt::Result<>());
    result = future.tryResult();

    EXPECT_THAT(result, Eq(true));
}

TEST_P(ConsumerImplTests, Drain)
{
    rmqt::Future<>::Pair fakeyDrainFuture = rmqt::Future<>::make();

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);

    EXPECT_CALL(*d_channel, drain()).WillOnce(Return(fakeyDrainFuture.second));
    rmqt::Future<> future = consumer->drain();
    bool result           = future.tryResult();
    EXPECT_THAT(result, Eq(false));
    fakeyDrainFuture.first(rmqt::Result<>());
    result = future.tryResult();

    EXPECT_THAT(result, Eq(true));
}

TEST_P(ConsumerImplTests, UpdateCallback)
{
    bsl::shared_ptr<rmqtestutil::MockUpdateReceiveChannel>
        mockUpdateReceiveChannel =
            bsl::make_shared<rmqtestutil::MockUpdateReceiveChannel>(d_ackQueue);
    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(mockUpdateReceiveChannel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);

    bsl::shared_ptr<rmqt::Exchange> exchangePtr =
        bsl::make_shared<rmqt::Exchange>("exchange");
    bsl::shared_ptr<rmqt::Queue> queuePtr =
        bsl::make_shared<rmqt::Queue>("queue");
    bsl::shared_ptr<rmqt::QueueBinding> queueBindingPtr =
        bsl::make_shared<rmqt::QueueBinding>(exchangePtr, queuePtr, "bindKey");
    rmqt::TopologyUpdate topologyUpdate;
    topologyUpdate.updates.push_back(
        rmqt::TopologyUpdate::SupportedUpdate(queueBindingPtr));

    rmqt::Future<> future = consumer->updateTopologyAsync(topologyUpdate);

    EXPECT_FALSE(future.tryResult());

    rmqamqpt::QueueBindOk queueBindOkMethod;
    d_eventLoop.post(
        bdlf::BindUtil::bind(&rmqamqp::SendChannel::processReceived,
                             mockUpdateReceiveChannel,
                             MessageHolder(rmqamqp::Message(rmqamqpt::Method(
                                 rmqamqpt::QueueMethod(queueBindOkMethod))))));
    EXPECT_TRUE(future.blockResult());
}

TEST_P(ConsumerImplTests, BindUnbind)
{
    bsl::shared_ptr<rmqtestutil::MockUpdateReceiveChannel>
        mockUpdateReceiveChannel =
            bsl::make_shared<rmqtestutil::MockUpdateReceiveChannel>(d_ackQueue);
    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(mockUpdateReceiveChannel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);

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

    rmqt::Future<> future = consumer->updateTopologyAsync(topologyUpdate);

    rmqamqpt::QueueBindOk queueBindOkMethod;
    d_eventLoop.post(
        bdlf::BindUtil::bind(&rmqamqp::SendChannel::processReceived,
                             mockUpdateReceiveChannel,
                             MessageHolder(rmqamqp::Message(rmqamqpt::Method(
                                 rmqamqpt::QueueMethod(queueBindOkMethod))))));
    EXPECT_FALSE(future.tryResult());

    rmqamqpt::QueueUnbindOk queueUnbindOkMethod;
    d_eventLoop.post(bdlf::BindUtil::bind(
        &rmqamqp::SendChannel::processReceived,
        mockUpdateReceiveChannel,
        MessageHolder(rmqamqp::Message(
            rmqamqpt::Method(rmqamqpt::QueueMethod(queueUnbindOkMethod))))));
    EXPECT_TRUE(future.blockResult());
}

TEST_P(ConsumerImplTests, DestructionInitiatesChannelClose)
{
    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    EXPECT_CALL(*d_channel, gracefulClose());
    consumer.reset();
    Mock::VerifyAndClearExpectations(&d_eventLoop);

    d_threadPool.stop();
}

TEST_P(ConsumerImplTests, UpdateCallbackFromTwoThreadsAtOnce)
{
    bsl::shared_ptr<rmqtestutil::MockUpdateReceiveChannel>
        mockUpdateReceiveChannel =
            bsl::make_shared<rmqtestutil::MockUpdateReceiveChannel>(d_ackQueue);
    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(mockUpdateReceiveChannel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);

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
    rmqt::Future<> future1 = consumer->updateTopologyAsync(topologyUpdate);
    rmqt::Future<> future2 = consumer->updateTopologyAsync(topologyUpdate);
    Mock::VerifyAndClearExpectations(&d_eventLoop);

    rmqamqpt::QueueBindOk queueBindOkMethod;
    d_eventLoop.post(
        bdlf::BindUtil::bind(&rmqamqp::SendChannel::processReceived,
                             mockUpdateReceiveChannel,
                             MessageHolder(rmqamqp::Message(rmqamqpt::Method(
                                 rmqamqpt::QueueMethod(queueBindOkMethod))))));
    EXPECT_TRUE(future1.blockResult());
    EXPECT_FALSE(future2.tryResult());
    d_eventLoop.post(
        bdlf::BindUtil::bind(&rmqamqp::SendChannel::processReceived,
                             mockUpdateReceiveChannel,
                             MessageHolder(rmqamqp::Message(rmqamqpt::Method(
                                 rmqamqpt::QueueMethod(queueBindOkMethod))))));
    EXPECT_TRUE(future2.blockResult());
}

TEST_P(ConsumerImplTests, TransformsInvertedInPublishedOrder)
{
    bsl::vector<char> inverseOrder;
    bsl::shared_ptr<TaggingTransformer> first =
        bsl::make_shared<TaggingTransformer>("first", 'f', &inverseOrder);
    bsl::shared_ptr<TaggingTransformer> second =
        bsl::make_shared<TaggingTransformer>("second", 's', &inverseOrder);

    // Registered in the opposite order to the one the producer applied
    d_transformers.push_back(second);
    d_transformers.push_back(first);

    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    bsl::vector<bsl::string> applied;
    applied.push_back("first");
    applied.push_back("second");

    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >();
    data->push_back('f');
    data->push_back('s');

    rmqt::Message message(data, transformedProperties(applied, true));

    rmqt::TransformState::Value transformState = rmqt::TransformState::NONE;
    EXPECT_CALL(d_mockCallback, onMessage(_))
        .WillOnce(RecordStateAndAck(&transformState));

    injectMessage(
        message,
        rmqt::Envelope(0, 0, "consumerTag", "exchange", "routing-key", false));

    d_threadPool.stop();

    EXPECT_THAT(transformState, Eq(rmqt::TransformState::OK));
    ASSERT_THAT(inverseOrder.size(), Eq(2u));
    EXPECT_THAT(inverseOrder[0], Eq('s'));
    EXPECT_THAT(inverseOrder[1], Eq('f'));
}

TEST_P(ConsumerImplTests, UntransformedMessageIsNone)
{
    bsl::vector<char> inverseOrder;
    d_transformers.push_back(
        bsl::make_shared<TaggingTransformer>("only", 'o', &inverseOrder));

    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    rmqt::Message message(bsl::make_shared<bsl::vector<uint8_t> >(5));

    rmqt::TransformState::Value transformState = rmqt::TransformState::OK;
    EXPECT_CALL(d_mockCallback, onMessage(_))
        .WillOnce(RecordStateAndAck(&transformState));

    injectMessage(
        message,
        rmqt::Envelope(0, 0, "consumerTag", "exchange", "routing-key", false));

    d_threadPool.stop();

    EXPECT_THAT(transformState, Eq(rmqt::TransformState::NONE));
    EXPECT_TRUE(inverseOrder.empty());
}

TEST_P(ConsumerImplTests, MarkersWithoutOrderHeaderIsInvalidHeader)
{
    bsl::vector<char> inverseOrder;
    bsl::shared_ptr<TaggingTransformer> first =
        bsl::make_shared<TaggingTransformer>("first", 'f', &inverseOrder);
    bsl::shared_ptr<TaggingTransformer> second =
        bsl::make_shared<TaggingTransformer>("second", 's', &inverseOrder);

    d_transformers.push_back(first);
    d_transformers.push_back(second);

    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    bsl::vector<bsl::string> applied;
    applied.push_back("first");
    applied.push_back("second");

    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >();
    data->push_back('f');
    data->push_back('s');

    rmqt::Message message(data, transformedProperties(applied, false));

    rmqt::TransformState::Value transformState = rmqt::TransformState::NONE;
    bsl::vector<uint8_t> payload;
    EXPECT_CALL(d_mockCallback, onMessage(_))
        .WillOnce(RecordDelivery(&transformState, &payload));

    injectMessage(
        message,
        rmqt::Envelope(0, 0, "consumerTag", "exchange", "routing-key", false));

    d_threadPool.stop();

    EXPECT_THAT(transformState,
                Eq(rmqt::TransformState::ERROR_TRANSFORM_INVALID_HEADER));
    EXPECT_THAT(payload, Eq(*data));
    EXPECT_TRUE(inverseOrder.empty());
}

TEST_P(ConsumerImplTests, FailedInverseTransformDeliversMessageAsReceived)
{
    bsl::vector<char> inverseOrder;
    bsl::shared_ptr<TaggingTransformer> only =
        bsl::make_shared<TaggingTransformer>("only", 'o', &inverseOrder);
    only->failInverse();
    d_transformers.push_back(only);

    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    bsl::vector<bsl::string> applied;
    applied.push_back("only");

    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >();
    data->push_back('o');

    rmqt::Message message(data, transformedProperties(applied, true));

    rmqt::TransformState::Value transformState = rmqt::TransformState::NONE;
    bsl::vector<uint8_t> payload;
    EXPECT_CALL(d_mockCallback, onMessage(_))
        .WillOnce(RecordDelivery(&transformState, &payload));

    injectMessage(
        message,
        rmqt::Envelope(0, 0, "consumerTag", "exchange", "routing-key", false));

    d_threadPool.stop();

    EXPECT_THAT(transformState,
                Eq(rmqt::TransformState::ERROR_TRANSFORM_FAILURE));
    EXPECT_THAT(payload, Eq(*data));

    // Unresolved, so rejected with requeue like any other message
    rmqt::ConsumerAck::Type ackType = rmqt::ConsumerAck::ACK;
    ASSERT_TRUE(popSingleAck(*d_ackQueue, &ackType));
    EXPECT_THAT(ackType, Eq(rmqt::ConsumerAck::REJECT_REQUEUE_TRUE));
}

TEST_P(ConsumerImplTests, UnknownTransformerInOrderHeaderIsUnregistered)
{
    bsl::vector<char> inverseOrder;
    d_transformers.push_back(
        bsl::make_shared<TaggingTransformer>("known", 'k', &inverseOrder));

    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    bsl::vector<bsl::string> applied;
    applied.push_back("unknown");

    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >();
    data->push_back('x');

    rmqt::Message message(data, transformedProperties(applied, true));

    rmqt::TransformState::Value transformState = rmqt::TransformState::NONE;
    bsl::vector<uint8_t> payload;
    EXPECT_CALL(d_mockCallback, onMessage(_))
        .WillOnce(RecordDelivery(&transformState, &payload));

    injectMessage(
        message,
        rmqt::Envelope(0, 0, "consumerTag", "exchange", "routing-key", false));

    d_threadPool.stop();

    EXPECT_THAT(transformState,
                Eq(rmqt::TransformState::ERROR_TRANSFORM_UNREGISTERED));
    EXPECT_THAT(payload, Eq(*data));
}

TEST_P(ConsumerImplTests, TransformedMessageWithNoTransformersIsNotUndone)
{
    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    bsl::vector<bsl::string> applied;
    applied.push_back("compression");

    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >();
    data->push_back('z');

    rmqt::Message message(data, transformedProperties(applied, true));

    rmqt::TransformState::Value transformState = rmqt::TransformState::NONE;
    bsl::vector<uint8_t> payload;
    EXPECT_CALL(d_mockCallback, onMessage(_))
        .WillOnce(RecordDelivery(&transformState, &payload));

    injectMessage(
        message,
        rmqt::Envelope(0, 0, "consumerTag", "exchange", "routing-key", false));

    d_threadPool.stop();

    EXPECT_THAT(transformState, Eq(rmqt::TransformState::NONE));
    EXPECT_THAT(payload, Eq(*data));
}

TEST_P(ConsumerImplTests, TransformerOwnedHeaderIsNotAMarker)
{
    bsl::vector<char> inverseOrder;
    d_transformers.push_back(bsl::make_shared<TaggingTransformer>(
        "compression", 'c', &inverseOrder));

    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    rmqt::Properties props;
    props.headers = bsl::make_shared<rmqt::FieldTable>();
    (*props.headers)["sdk.transform.compression.alg"] =
        rmqt::FieldValue(bsl::string("zstd"));
    (*props.headers)["sdk.transform.compression.size"] =
        rmqt::FieldValue(static_cast<int64_t>(5));
    // Not a marker, despite the value markers are set to
    (*props.headers)["sdk.transform.compression.done"] =
        rmqt::FieldValue(bsl::string("ok"));

    rmqt::Message message(bsl::make_shared<bsl::vector<uint8_t> >(5), props);

    rmqt::TransformState::Value transformState = rmqt::TransformState::OK;
    EXPECT_CALL(d_mockCallback, onMessage(_))
        .WillOnce(RecordStateAndAck(&transformState));

    injectMessage(
        message,
        rmqt::Envelope(0, 0, "consumerTag", "exchange", "routing-key", false));

    d_threadPool.stop();

    EXPECT_THAT(transformState, Eq(rmqt::TransformState::NONE));
}

TEST_P(ConsumerImplTests, TransformerOwnedHeaderDoesNotPreventUndo)
{
    bsl::vector<char> inverseOrder;
    d_transformers.push_back(
        bsl::make_shared<TaggingTransformer>("reverse", 'r', &inverseOrder));

    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    bsl::vector<bsl::string> applied;
    applied.push_back("reverse");
    rmqt::Properties props = transformedProperties(applied, true);
    (*props.headers)["sdk.transform.reverse.done"] =
        rmqt::FieldValue(bsl::string("ok"));

    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >();
    data->push_back('r');

    rmqt::Message message(data, props);

    rmqt::TransformState::Value transformState = rmqt::TransformState::NONE;
    bsl::vector<uint8_t> payload;
    EXPECT_CALL(d_mockCallback, onMessage(_))
        .WillOnce(RecordDelivery(&transformState, &payload));

    injectMessage(
        message,
        rmqt::Envelope(0, 0, "consumerTag", "exchange", "routing-key", false));

    d_threadPool.stop();

    EXPECT_THAT(transformState, Eq(rmqt::TransformState::OK));
    EXPECT_TRUE(payload.empty());
    ASSERT_THAT(inverseOrder.size(), Eq(1u));
    EXPECT_THAT(inverseOrder[0], Eq('r'));
}

TEST_P(ConsumerImplTests, MalformedOrderHeaderIsInvalidHeader)
{
    bsl::vector<char> inverseOrder;
    d_transformers.push_back(
        bsl::make_shared<TaggingTransformer>("only", 'o', &inverseOrder));

    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    bsl::vector<bsl::string> applied;
    applied.push_back("only");
    rmqt::Properties props = transformedProperties(applied, true);
    (*props.headers)[rmqp::TransformHeader::k_ORDER] =
        rmqt::FieldValue(static_cast<int32_t>(1));

    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >();
    data->push_back('o');

    rmqt::Message message(data, props);

    rmqt::TransformState::Value transformState = rmqt::TransformState::NONE;
    bsl::vector<uint8_t> payload;
    EXPECT_CALL(d_mockCallback, onMessage(_))
        .WillOnce(RecordDelivery(&transformState, &payload));

    injectMessage(
        message,
        rmqt::Envelope(0, 0, "consumerTag", "exchange", "routing-key", false));

    d_threadPool.stop();

    EXPECT_THAT(transformState,
                Eq(rmqt::TransformState::ERROR_TRANSFORM_INVALID_HEADER));
    EXPECT_THAT(payload, Eq(*data));
    EXPECT_TRUE(inverseOrder.empty());
}

TEST_P(ConsumerImplTests, OrderHeaderNotMatchingMarkersIsInvalidHeader)
{
    bsl::vector<char> inverseOrder;
    d_transformers.push_back(
        bsl::make_shared<TaggingTransformer>("only", 'o', &inverseOrder));
    d_transformers.push_back(
        bsl::make_shared<TaggingTransformer>("other", 't', &inverseOrder));

    rmqamqp::ReceiveChannel::MessageCallback injectMessage;
    EXPECT_CALL(*d_channel, consume(_, _, _))
        .WillOnce(DoAll(SaveArg<1>(&injectMessage), Return(rmqt::Result<>())));

    bsl::shared_ptr<rmqa::ConsumerImpl> consumer =
        d_factory->create(d_channel,
                          bsl::ref(d_queue),
                          d_callback,
                          d_consumerTag,
                          bsl::ref(d_threadPool),
                          bsl::ref(d_eventLoop),
                          d_ackQueue,
                          d_transformers);
    consumer->start();

    // Each message carries the markers for "only" and "other"
    const char* orders[] = {
        "",                   // empty
        ",",                  // empty names
        "only,,other",        // empty name between valid ones
        "only",               // marker for "other" not listed
        "only,other,only",    // repeated
        "only,other.alg",     // not a valid name
        "only,other,missing", // listed without a marker
        "missing,only,other", // listed without a marker, undone last
    };

    const size_t numOrders = sizeof(orders) / sizeof(orders[0]);

    bsl::vector<bsl::string> applied;
    applied.push_back("only");
    applied.push_back("other");

    // Messages may be delivered on any thread pool thread, so each payload
    // identifies its case
    bslmt::Mutex mutex;
    bsl::map<uint8_t, rmqt::TransformState::Value> states;
    EXPECT_CALL(d_mockCallback, onMessage(_))
        .Times(static_cast<int>(numOrders))
        .WillRepeatedly(RecordStateByPayload(&mutex, &states));

    for (size_t i = 0; i < numOrders; ++i) {
        rmqt::Properties props = transformedProperties(applied, true);
        (*props.headers)[rmqp::TransformHeader::k_ORDER] =
            rmqt::FieldValue(bsl::string(orders[i]));

        injectMessage(
            rmqt::Message(bsl::make_shared<bsl::vector<uint8_t> >(
                              1, static_cast<uint8_t>(i)),
                          props),
            rmqt::Envelope(
                0, 0, "consumerTag", "exchange", "routing-key", false));
    }

    d_threadPool.stop();

    for (size_t i = 0; i < numOrders; ++i) {
        SCOPED_TRACE(orders[i]);
        EXPECT_THAT(states[static_cast<uint8_t>(i)],
                    Eq(rmqt::TransformState::ERROR_TRANSFORM_INVALID_HEADER));
    }
    EXPECT_TRUE(inverseOrder.empty());
}

RMQTESTUTIL_TESTSUITE_P(AllMembers,
                        ConsumerImplTests,
                        Values(CONSUMER, TRACING_CONSUMER),
                        ConsumerImplTests::PrintParamName());
