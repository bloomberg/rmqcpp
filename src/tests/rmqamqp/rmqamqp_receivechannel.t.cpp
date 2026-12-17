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

#include <rmqamqp_receivechannel.h>

#include <rmqamqp_channeltests.t.h>
#include <rmqamqp_framer.h>
#include <rmqamqp_metrics.h>

#include <rmqamqpt_basicconsumeok.h>
#include <rmqamqpt_basicmethod.h>
#include <rmqamqpt_basicqos.h>
#include <rmqamqpt_basicqosok.h>
#include <rmqamqpt_method.h>
#include <rmqio_retryhandler.h>
#include <rmqt_consumerack.h>
#include <rmqt_consumerackbatch.h>
#include <rmqt_consumerconfig.h>
#include <rmqt_envelope.h>
#include <rmqt_fieldvalue.h>
#include <rmqt_message.h>
#include <rmqt_properties.h>
#include <rmqt_topology.h>
#include <rmqtestutil_mockmetricpublisher.h>
#include <rmqtestutil_testsuite.t.h>

#include <bdlf_bind.h>
#include <bdlt_currenttime.h>
#include <bdlt_datetimeinterval.h>

#include <bsl_functional.h>
#include <bsl_memory.h>
#include <bsl_optional.h>
#include <bsl_stdexcept.h>

#include <bsl_utility.h>
#include <bsl_vector.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

using namespace BloombergLP;
using namespace rmqamqp;
using namespace ::testing;

namespace {
const char* TEST_VHOST = "vhostname";

void noopHungTimerCallback(rmqio::Timer::InterruptReason) {}

template <typename MethodClassT, typename MethodTypeT>
const MethodTypeT& MethodGetter(const bsl::shared_ptr<rmqamqp::Message>& msg)
{
    if (msg->is<rmqamqpt::Method>() &&
        msg->the<rmqamqpt::Method>().is<MethodClassT>()) {
        const MethodClassT& mc =
            msg->the<rmqamqpt::Method>().template the<MethodClassT>();
        if (mc.template is<MethodTypeT>()) {
            return mc.template the<MethodTypeT>();
        }
    }
    throw bsl::runtime_error("MethodMatcher: No Match");
}

MATCHER_P(EXPECT_QOSPREFETCH_IS, pf, "Prefetch isn't " + PrintToString(pf))
{
    try {
        return MethodGetter<rmqamqpt::BasicMethod, rmqamqpt::BasicQoS>(arg)
                   .prefetchCount() == pf;
    }
    catch (...) {
        return false;
    }
}

MATCHER_P(EXPECT_CONSUME_IS,
          consume,
          "Consume Isn't: " + PrintToString(consume))
{
    try {
        return MethodGetter<rmqamqpt::BasicMethod, rmqamqpt::BasicConsume>(
                   arg) == consume;
    }
    catch (...) {
        return false;
    }
}

MATCHER_P(EXPECT_CANCEL_IS, cancel, "Cancel Isn't: " + PrintToString(cancel))
{
    try {
        return MethodGetter<rmqamqpt::BasicMethod, rmqamqpt::BasicCancel>(
                   arg) == cancel;
    }
    catch (...) {
        return false;
    }
}

using namespace bdlf::PlaceHolders;

class ReceiveChannelTests : public rmqamqp::ChannelTests {
  public:
    StrictMock<rmqamqp::ReceiveChannel::MessageCallback> d_onNewMessage;
    bsl::string d_consumerTag;
    bsl::shared_ptr<rmqt::ConsumerAckQueue> d_ackQueue;
    bsl::shared_ptr<rmqtestutil::MockMetricPublisher> d_metricPublisher;
    bsl::vector<bsl::pair<bsl::string, bsl::string> > d_vhostTag;
    bsl::vector<bsl::pair<bsl::string, bsl::string> > d_metricTags;

    ReceiveChannelTests()
    : rmqamqp::ChannelTests()
    , d_onNewMessage(bdlf::BindUtil::bind(&rmqamqp::Callback::onNewMessage,
                                          &d_callback,
                                          _1))
    , d_consumerTag("test-tag")
    , d_ackQueue(bsl::make_shared<rmqt::ConsumerAckQueue>())
    , d_metricPublisher(bsl::make_shared<rmqtestutil::MockMetricPublisher>())
    {
        d_vhostTag.push_back(bsl::pair<bsl::string, bsl::string>(
            rmqamqp::Metrics::VHOST_TAG, TEST_VHOST));

        d_metricTags = d_vhostTag;

        EXPECT_CALL(d_callback, onPermanentlyClosed(_)).Times(AnyNumber());
    }

    void ackOrNackMessage(rmqamqp::ReceiveChannel& rc,
                          const rmqt::Envelope& id,
                          rmqt::ConsumerAck::Type type)
    {
        bsl::shared_ptr<rmqt::ConsumerAckBatch> batch =
            bsl::make_shared<rmqt::ConsumerAckBatch>();
        batch->addAck(rmqt::ConsumerAck(id, type));
        d_ackQueue->pushBack(batch);
        rc.consumeAckBatchFromQueue();
    }

    void ackMessage(rmqamqp::ReceiveChannel& rc, const rmqt::Envelope& id)
    {
        ackOrNackMessage(rc, id, rmqt::ConsumerAck::ACK);
    }

    void nackMessage(rmqamqp::ReceiveChannel& rc,
                     const rmqt::Envelope& id,
                     bool requeue = true)
    {
        ackOrNackMessage(rc,
                         id,
                         requeue ? rmqt::ConsumerAck::NACK_REQUEUE_TRUE
                                 : rmqt::ConsumerAck::NACK_REQUEUE_FALSE);
    }

    void rejectMessage(rmqamqp::ReceiveChannel& rc,
                       const rmqt::Envelope& id,
                       bool requeue = true)
    {
        ackOrNackMessage(rc,
                         id,
                         requeue ? rmqt::ConsumerAck::REJECT_REQUEUE_TRUE
                                 : rmqt::ConsumerAck::REJECT_REQUEUE_FALSE);
    }

    void setupConsumerNoReply(rmqamqp::ReceiveChannel& rc,
                              const bsl::string& consumerTag = "")
    {
        const bsl::string tag =
            consumerTag.empty() ? d_consumerTag : consumerTag;
        rc.consume(d_queue, d_onNewMessage, tag);
    }

    void consumerReply(rmqamqp::ReceiveChannel& rc,
                       const bsl::string& consumerTag = "")
    {
        rc.processReceived(rmqamqp::Message(
            rmqamqpt::Method(rmqamqpt::BasicMethod(rmqamqpt::BasicConsumeOk(
                consumerTag.empty() ? d_consumerTag : consumerTag)))));
    }

    void setupConsumer(rmqamqp::ReceiveChannel& rc,
                       const bsl::string& consumerTag = "")
    {
        EXPECT_CALL(d_callback, onAsyncWrite(_, _))
            .WillOnce(InvokeArgument<1>());
        setupConsumerNoReply(rc, consumerTag);
        EXPECT_THAT(rc.state(), Eq(rmqamqp::Channel::AWAITING_REPLY));
        consumerReply(rc, consumerTag);
        EXPECT_THAT(rc.state(), Eq(rmqamqp::Channel::READY));
    }

    void receiveBasicQoSOk(rmqamqp::ReceiveChannel& rc)
    {
        rc.processReceived(rmqamqp::Message(
            rmqamqpt::Method(rmqamqpt::BasicMethod(rmqamqpt::BasicQoSOk()))));
    }

    void expectBasicQoS()
    {
        EXPECT_CALL(
            d_callback,
            onAsyncWrite(Pointee(MethodMsgTypeEq(rmqamqpt::Method(
                             rmqamqpt::BasicMethod(rmqamqpt::BasicQoS())))),
                         _))
            .WillOnce(InvokeArgument<1>()); // qos
    }

    void receiveBasicConsumeOk(rmqamqp::ReceiveChannel& rc,
                               const bsl::string& tag)
    {
        rc.processReceived(rmqamqp::Message(rmqamqpt::Method(
            rmqamqpt::BasicMethod(rmqamqpt::BasicConsumeOk(tag)))));
    }

    void expectBasicConsume()
    {
        EXPECT_CALL(
            d_callback,
            onAsyncWrite(Pointee(MethodMsgTypeEq(rmqamqpt::Method(
                             rmqamqpt::BasicMethod(rmqamqpt::BasicConsume())))),
                         _))
            .WillOnce(InvokeArgument<1>()); // consume
    }

    void notExpectBasicConsume()
    {
        EXPECT_CALL(
            d_callback,
            onAsyncWrite(Pointee(MethodMsgTypeEq(rmqamqpt::Method(
                             rmqamqpt::BasicMethod(rmqamqpt::BasicConsume())))),
                         _))
            .Times(0);
    }

    void receiveBasicCancelOk(rmqamqp::ReceiveChannel& rc,
                              const bsl::string& tag)
    {
        rc.processReceived(rmqamqp::Message(rmqamqpt::Method(
            rmqamqpt::BasicMethod(rmqamqpt::BasicCancelOk(tag)))));
    }

    void expectBasicCancel()
    {
        EXPECT_CALL(
            d_callback,
            onAsyncWrite(Pointee(MethodMsgTypeEq(rmqamqpt::Method(
                             rmqamqpt::BasicMethod(rmqamqpt::BasicCancel())))),
                         _))
            .WillOnce(InvokeArgument<1>()); // cancel
    }

    void notExpectBasicCancel()
    {
        EXPECT_CALL(
            d_callback,
            onAsyncWrite(Pointee(MethodMsgTypeEq(rmqamqpt::Method(
                             rmqamqpt::BasicMethod(rmqamqpt::BasicCancel())))),
                         _))
            .Times(0);
    }

    void expectChannelClose()
    {
        EXPECT_CALL(d_callback,
                    onAsyncWrite(Pointee(MethodMsgTypeEq(
                                     rmqamqpt::Method(rmqamqpt::ChannelMethod(
                                         rmqamqpt::ChannelClose())))),
                                 _))
            .WillOnce(InvokeArgument<1>()); // close
    }

    void receiveBasicCancel(rmqamqp::ReceiveChannel& rc, const bsl::string& tag)
    {
        rc.processReceived(rmqamqp::Message(rmqamqpt::Method(
            rmqamqpt::BasicMethod(rmqamqpt::BasicCancel(tag)))));
    }

    void makeReady(rmqamqp::ReceiveChannel& rc)
    {
        openAndSendTopology(rc);
        expectBasicQoS();
        queueDeclareReply(rc);

        EXPECT_THAT(rc.state(), Eq(rmqamqp::Channel::AWAITING_REPLY));

        receiveBasicQoSOk(rc);
    }

    /// Reset the channel and reopen it as far as sending Basic.QoS
    void resetAndReopenUntilQoSInFlight(rmqamqp::ReceiveChannel& rc)
    {
        rc.reset();
        openAndSendTopology(rc);
        expectBasicQoS();
        queueDeclareReply(rc);
        EXPECT_THAT(rc.state(), Eq(rmqamqp::Channel::AWAITING_REPLY));
    }

    void setupPausedConsumer(rmqamqp::ReceiveChannel& rc)
    {
        setupConsumer(rc, d_consumerTag);
        expectBasicCancel();
        rc.pause();
        receiveBasicCancelOk(rc, d_consumerTag);
        EXPECT_TRUE(rc.consumerIsPaused());
    }

    void receiveMessage(rmqamqp::ReceiveChannel& rc,
                        uint64_t deliveryTag,
                        const bsl::string& consumerTag = "")
    {
        EXPECT_CALL(d_callback, onNewMessage(_));
        rc.processReceived(rmqamqp::Message(
            rmqamqpt::Method(rmqamqpt::BasicMethod(rmqamqpt::BasicDeliver(
                consumerTag.empty() ? d_consumerTag : consumerTag,
                deliveryTag,
                false,
                "exchange",
                "routing-key")))));
        rc.processReceived(rmqamqp::Message(rmqt::Message()));
    }

    void ackExpectations(uint64_t deliveryTag, bool multiple = false)
    {
        EXPECT_CALL(
            d_callback,
            onAsyncWrite(::testing::Pointee(MessageEq(rmqamqp::Message(
                             rmqamqpt::Method(rmqamqpt::BasicMethod(
                                 rmqamqpt::BasicAck(deliveryTag, multiple)))))),
                         _))
            .WillOnce(InvokeArgument<1>());
    }

    bsl::shared_ptr<ReceiveChannel> makeReceiveChannel(
        size_t prefetchCount                    = 100,
        bsl::optional<int64_t> consumerPriority = bsl::optional<int64_t>(),
        const bool channelPausedOnOpen          = false)
    {
        rmqt::ConsumerConfig consumerConfig(
            rmqt::ConsumerConfig::generateConsumerTag(), prefetchCount);
        consumerConfig.setConsumerPriority(consumerPriority);

        return bsl::make_shared<ReceiveChannel>(
            d_topology,
            d_onAsyncWrite,
            d_retryHandler,
            d_metricPublisher,
            consumerConfig,
            TEST_VHOST,
            d_ackQueue,
            d_timerFactory->createWithCallback(&noopHungTimerCallback),
            d_connErrorCb,
            bdlf::BindUtil::bind(
                &rmqamqp::Callback::onPermanentlyClosed, &d_callback, _1),
            channelPausedOnOpen);
    }
};

} // namespace

TEST_F(ReceiveChannelTests, Breathing)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();
}

TEST_F(ReceiveChannelTests, SetsQoSAfterTopologyLoaded)
{
    const size_t PREFETCH_COUNT = 50;

    bsl::shared_ptr<ReceiveChannel> receiveChannel =
        makeReceiveChannel(PREFETCH_COUNT);
    openAndSendTopology(*receiveChannel);

    EXPECT_CALL(d_callback,
                onAsyncWrite(EXPECT_QOSPREFETCH_IS(PREFETCH_COUNT), _))
        .WillOnce(InvokeArgument<1>());

    queueDeclareReply(*receiveChannel);

    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::AWAITING_REPLY));

    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::BasicMethod(rmqamqpt::BasicQoSOk()))));

    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
}

TEST_F(ReceiveChannelTests, Consume)
{
    int64_t consumerPriority = 5;
    bsl::shared_ptr<ReceiveChannel> receiveChannel =
        makeReceiveChannel(100, consumerPriority);

    makeReady(*receiveChannel);

    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    rmqt::FieldTable consumeArguments;
    consumeArguments["x-priority"] = consumerPriority;
    EXPECT_CALL(
        d_callback,
        onAsyncWrite(EXPECT_CONSUME_IS(rmqamqpt::BasicConsume(
                         "test-queue", d_consumerTag, consumeArguments)),
                     _))
        .WillOnce(InvokeArgument<1>());

    rmqt::Result<> result =
        receiveChannel->consume(d_queue, d_onNewMessage, d_consumerTag);

    EXPECT_TRUE(result);
    EXPECT_FALSE(receiveChannel->consumerIsActive());

    receiveChannel->processReceived(rmqamqp::Message(rmqamqpt::Method(
        rmqamqpt::BasicMethod(rmqamqpt::BasicConsumeOk(d_consumerTag)))));

    EXPECT_TRUE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, HandleReopen)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);

    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    setupConsumer(*receiveChannel);

    EXPECT_TRUE(receiveChannel->consumerIsActive());

    openExpectations();
    expectBasicQoS();

    EXPECT_CALL(
        d_callback,
        onAsyncWrite(Pointee(MethodMsgTypeEq(rmqamqpt::Method(
                         rmqamqpt::BasicMethod(rmqamqpt::BasicConsume())))),
                     _))
        .WillOnce(InvokeArgument<1>()); // Consumer

    // Re-open the channel
    EXPECT_CALL(*d_retryHandler, retry(_)).WillOnce(InvokeArgument<0>());

    receiveChannel->reset(true);

    openOkReply(*receiveChannel);
    queueDeclareReply(*receiveChannel);
    receiveBasicQoSOk(*receiveChannel);
    consumerReply(*receiveChannel);

    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
}

TEST_F(ReceiveChannelTests, OpenPaused)
{
    const bool channelPausedOnOpen = true;
    bsl::shared_ptr<ReceiveChannel> receiveChannel =
        makeReceiveChannel(100, 5, channelPausedOnOpen);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    notExpectBasicConsume();
    receiveChannel->consume(d_queue, d_onNewMessage, d_consumerTag);
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, OpenPausedBeforeResume)
{
    const bool channelPausedOnOpen = true;
    bsl::shared_ptr<ReceiveChannel> receiveChannel =
        makeReceiveChannel(100, 5, channelPausedOnOpen);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    // Resume
    notExpectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_FALSE(!!wereResumed.tryResult());
    EXPECT_THAT(wereResumed.tryResult().error(),
                Eq("Resume called with no existing consumer"));
}

TEST_F(ReceiveChannelTests, ReopenPaused)
{
    const bool channelPausedOnOpen = true;
    bsl::shared_ptr<ReceiveChannel> receiveChannel =
        makeReceiveChannel(100, 5, channelPausedOnOpen);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    openExpectations();
    expectBasicQoS();

    // Re-open the channel
    EXPECT_CALL(*d_retryHandler, retry(_)).WillOnce(InvokeArgument<0>());
    receiveChannel->reset(true);

    openOkReply(*receiveChannel);
    queueDeclareReply(*receiveChannel);
    receiveBasicQoSOk(*receiveChannel);

    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
}

TEST_F(ReceiveChannelTests, ReopenPausedBeforeConsume)
{
    const bool channelPausedOnOpen = true;
    bsl::shared_ptr<ReceiveChannel> receiveChannel =
        makeReceiveChannel(100, 5, channelPausedOnOpen);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    openExpectations();
    expectBasicQoS();

    // Re-open the channel
    EXPECT_CALL(*d_retryHandler, retry(_)).WillOnce(InvokeArgument<0>());
    receiveChannel->reset(true);

    openOkReply(*receiveChannel);
    queueDeclareReply(*receiveChannel);
    receiveBasicQoSOk(*receiveChannel);

    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    // Consume
    notExpectBasicConsume();
    receiveChannel->consume(d_queue, d_onNewMessage, d_consumerTag);
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, ReopenPausedAfterConsume)
{
    const bool channelPausedOnOpen = true;
    bsl::shared_ptr<ReceiveChannel> receiveChannel =
        makeReceiveChannel(100, 5, channelPausedOnOpen);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    // Consume
    notExpectBasicConsume();
    receiveChannel->consume(d_queue, d_onNewMessage, d_consumerTag);
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    openExpectations();
    expectBasicQoS();
    notExpectBasicConsume();

    // Re-open the channel
    EXPECT_CALL(*d_retryHandler, retry(_)).WillOnce(InvokeArgument<0>());
    receiveChannel->reset(true);

    openOkReply(*receiveChannel);
    queueDeclareReply(*receiveChannel);
    receiveBasicQoSOk(*receiveChannel);

    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, BadQueueHandleThrows)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();
    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    rmqt::QueueHandle badQueueHandle(bsl::make_shared<rmqt::Queue>());
    rmqt::Result<> result =
        receiveChannel->consume(badQueueHandle, d_onNewMessage, d_consumerTag);
    EXPECT_TRUE(!result);
}

TEST_F(ReceiveChannelTests, UnknownConsumeTag)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();
    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    EXPECT_CALL(d_callback,
                onAsyncWrite(EXPECT_CONSUME_IS(rmqamqpt::BasicConsume(
                                 "test-queue", d_consumerTag)),
                             _))
        .WillOnce(InvokeArgument<1>());

    receiveChannel->consume(d_queue, d_onNewMessage, d_consumerTag);

    EXPECT_FALSE(receiveChannel->consumerIsActive());

    EXPECT_CALL(
        d_callback,
        onAsyncWrite(Pointee(MethodMsgTypeEq(rmqamqpt::Method(
                         rmqamqpt::ChannelMethod(rmqamqpt::ChannelClose())))),
                     _))
        .WillOnce(InvokeArgument<1>());

    receiveChannel->processReceived(rmqamqp::Message(rmqamqpt::Method(
        rmqamqpt::BasicMethod(rmqamqpt::BasicConsumeOk("unknown")))));

    EXPECT_THAT(receiveChannel->state(),
                Eq(rmqamqp::Channel::CHANNEL_CLOSE_SENT));

    // Re-open the channel
    EXPECT_CALL(*d_retryHandler, retry(_)).WillOnce(InvokeArgument<0>());

    EXPECT_CALL(
        d_callback,
        onAsyncWrite(Pointee(MessageEq(rmqamqp::Message(rmqamqpt::Method(
                         rmqamqpt::ChannelMethod(rmqamqpt::ChannelOpen()))))),
                     _))
        .WillOnce(InvokeArgument<1>());

    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::ChannelMethod(rmqamqpt::ChannelCloseOk()))));

    EXPECT_FALSE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, Deliver)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    setupConsumer(*receiveChannel);

    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::BasicMethod(rmqamqpt::BasicDeliver(
            d_consumerTag, 1, false, "exchange", "routing-key")))));
    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));

    EXPECT_CALL(d_callback, onNewMessage(_));
    receiveChannel->processReceived(rmqamqp::Message(rmqt::Message()));
    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));
}

TEST_F(ReceiveChannelTests, UnexpectedDeliver)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    setupConsumer(*receiveChannel);

    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::BasicMethod(rmqamqpt::BasicDeliver(
            "unexpected-consumer", 1, false, "exchange", "routing-key")))));
    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));

    EXPECT_CALL(
        d_callback,
        onAsyncWrite(
            Pointee(MessageEq(rmqamqp::Message(
                rmqamqpt::Method(rmqamqpt::ChannelMethod(rmqamqpt::ChannelClose(
                    rmqamqpt::Constants::NOT_FOUND, "Invalid ConsumerTag")))))),
            _))
        .WillOnce(InvokeArgument<1>());
    receiveChannel->processReceived(rmqamqp::Message(rmqt::Message()));

    EXPECT_THAT(receiveChannel->state(),
                Eq(rmqamqp::Channel::CHANNEL_CLOSE_SENT));
}

TEST_F(ReceiveChannelTests, OversizedDeliveryRejectedWithoutRequeue)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel);

    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::BasicMethod(rmqamqpt::BasicDeliver(
            d_consumerTag, 1, false, "exchange", "routing-key")))));

    EXPECT_CALL(d_callback, onNewMessage(_)).Times(0);
    EXPECT_CALL(
        d_callback,
        onAsyncWrite(
            Pointee(MessageEq(rmqamqp::Message(rmqamqpt::Method(
                rmqamqpt::BasicMethod(rmqamqpt::BasicReject(1, false)))))),
            _))
        .WillOnce(InvokeArgument<1>());
    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqp::OversizeMessage(rmqamqp::OversizeMessage::BODY_TOO_LARGE,
                                 Framer::maxContentBodySize() + 1,
                                 rmqt::Properties(),
                                 bsl::nullopt)));

    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
}

TEST_F(ReceiveChannelTests, OversizedDeliveryAfterChannelCloseSentIsDropped)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel);

    expectChannelClose();
    receiveChannel->gracefulClose();
    ASSERT_THAT(receiveChannel->state(),
                Eq(rmqamqp::Channel::CHANNEL_CLOSE_SENT));

    EXPECT_CALL(d_callback, onAsyncWrite(_, _)).Times(0);
    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::BasicMethod(rmqamqpt::BasicDeliver(
            d_consumerTag, 1, false, "exchange", "routing-key")))));
    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqp::OversizeMessage(rmqamqp::OversizeMessage::BODY_TOO_LARGE,
                                 Framer::maxContentBodySize() + 1,
                                 rmqt::Properties(),
                                 bsl::nullopt)));
}

TEST_F(ReceiveChannelTests, OversizeMessageAfterChannelCloseSentIsDropped)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel);

    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::BasicMethod(rmqamqpt::BasicDeliver(
            d_consumerTag, 1, false, "exchange", "routing-key")))));

    expectChannelClose();
    receiveChannel->gracefulClose();
    ASSERT_THAT(receiveChannel->state(),
                Eq(rmqamqp::Channel::CHANNEL_CLOSE_SENT));

    EXPECT_CALL(d_callback, onAsyncWrite(_, _)).Times(0);
    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqp::OversizeMessage(rmqamqp::OversizeMessage::BODY_TOO_LARGE,
                                 Framer::maxContentBodySize() + 1,
                                 rmqt::Properties(),
                                 bsl::nullopt)));
}

TEST_F(ReceiveChannelTests, OversizedDeliveryForUnknownConsumerClosesChannel)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel);

    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::BasicMethod(rmqamqpt::BasicDeliver(
            "unexpected-consumer", 1, false, "exchange", "routing-key")))));

    EXPECT_CALL(
        d_callback,
        onAsyncWrite(
            Pointee(MessageEq(rmqamqp::Message(
                rmqamqpt::Method(rmqamqpt::ChannelMethod(rmqamqpt::ChannelClose(
                    rmqamqpt::Constants::NOT_FOUND, "Invalid ConsumerTag")))))),
            _))
        .WillOnce(InvokeArgument<1>());
    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqp::OversizeMessage(rmqamqp::OversizeMessage::BODY_TOO_LARGE,
                                 Framer::maxContentBodySize() + 1,
                                 rmqt::Properties(),
                                 bsl::nullopt)));

    EXPECT_THAT(receiveChannel->state(),
                Eq(rmqamqp::Channel::CHANNEL_CLOSE_SENT));
}

TEST_F(ReceiveChannelTests, PendingOversizedRejectKeepsMessageId)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel);

    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::BasicMethod(rmqamqpt::BasicDeliver(
            d_consumerTag, 1, false, "exchange", "routing-key")))));

    rmqt::Properties properties;
    properties.messageId = "message-id";
    EXPECT_CALL(
        d_callback,
        onAsyncWrite(
            Pointee(MessageEq(rmqamqp::Message(rmqamqpt::Method(
                rmqamqpt::BasicMethod(rmqamqpt::BasicReject(1, false)))))),
            _));
    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqp::OversizeMessage(rmqamqp::OversizeMessage::BODY_TOO_LARGE,
                                 Framer::maxContentBodySize() + 1,
                                 properties,
                                 bsl::nullopt)));

    const MessageStore<rmqt::Message>::MessageList pending =
        receiveChannel->getMessagesOlderThan(bdlt::CurrentTime::utc() +
                                             bdlt::DatetimeInterval(1));
    ASSERT_THAT(pending, SizeIs(1));
    EXPECT_THAT(pending[0].second.first.properties().messageId.value_or(""),
                Eq("message-id"));
}

TEST_F(ReceiveChannelTests, ServerCancels)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    setupConsumer(*receiveChannel, "consumer1");
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    receiveMessage(*receiveChannel, 1, "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    EXPECT_CALL(
        d_callback,
        onAsyncWrite(Pointee(MessageEq(rmqamqp::Message(rmqamqpt::Method(
                         rmqamqpt::ChannelMethod(rmqamqpt::ChannelClose(
                             rmqamqpt::Constants::REPLY_SUCCESS,
                             "Closing Channel due to consumer cancel",
                             rmqamqpt::Constants::NO_CLASS,
                             rmqamqpt::Constants::NO_METHOD)))))),
                     _))
        .WillOnce(InvokeArgument<1>());

    receiveChannel->processReceived(rmqamqp::Message(rmqamqpt::Method(
        rmqamqpt::BasicMethod(rmqamqpt::BasicCancel("consumer1")))));

    EXPECT_THAT(receiveChannel->state(),
                Eq(rmqamqp::Channel::CHANNEL_CLOSE_SENT));

    // Ensure the channel re-opens when the broker sends CloseOk
    EXPECT_CALL(*d_retryHandler, retry(_));

    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::ChannelMethod(rmqamqpt::ChannelCloseOk()))));

    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::CLOSED));
}

TEST_F(ReceiveChannelTests, NoAckAfterChannelCloseSent)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const rmqt::Envelope envelope(1,
                                  receiveChannel->lifetimeId(),
                                  "consumer1",
                                  "exchange",
                                  "routing-key",
                                  false);
    receiveMessage(*receiveChannel, envelope.deliveryTag(), "consumer1");

    EXPECT_CALL(d_callback, onAsyncWrite(_, _)).WillOnce(InvokeArgument<1>());
    receiveChannel->processReceived(rmqamqp::Message(rmqamqpt::Method(
        rmqamqpt::BasicMethod(rmqamqpt::BasicCancel("consumer1")))));
    ASSERT_THAT(receiveChannel->state(),
                Eq(rmqamqp::Channel::CHANNEL_CLOSE_SENT));

    EXPECT_CALL(d_callback, onAsyncWrite(_, _)).Times(0);
    ackMessage(*receiveChannel, envelope);
}

TEST_F(ReceiveChannelTests, NoAckAfterChannelCloseOkSent)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const rmqt::Envelope envelope(1,
                                  receiveChannel->lifetimeId(),
                                  "consumer1",
                                  "exchange",
                                  "routing-key",
                                  false);
    receiveMessage(*receiveChannel, envelope.deliveryTag(), "consumer1");

    EXPECT_CALL(
        d_callback,
        onAsyncWrite(Pointee(MethodMsgTypeEq(rmqamqpt::Method(
                         rmqamqpt::ChannelMethod(rmqamqpt::ChannelCloseOk())))),
                     _));
    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::ChannelMethod(rmqamqpt::ChannelClose(
            rmqamqpt::Constants::REPLY_SUCCESS, "Closing Channel")))));
    ASSERT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::CLOSED));

    EXPECT_CALL(d_callback, onAsyncWrite(_, _)).Times(0);
    ackMessage(*receiveChannel, envelope);
}

TEST_F(ReceiveChannelTests, AckMessage)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    setupConsumer(*receiveChannel, "consumer1");
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    const uint64_t deliveryTag = 40;

    rmqt::Envelope id_ack(deliveryTag,
                          receiveChannel->lifetimeId(),
                          "consumer1",
                          "exchange",
                          "routing-key",
                          false);
    receiveMessage(*receiveChannel, id_ack.deliveryTag(), "consumer1");
    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));
    ackExpectations(id_ack.deliveryTag());
    ackMessage(*receiveChannel, id_ack);
    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));
}

TEST_F(ReceiveChannelTests, NackMessage)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    setupConsumer(*receiveChannel, "consumer1");
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    const uint64_t deliveryTag = 41;
    rmqt::Envelope id_nack(deliveryTag,
                           receiveChannel->lifetimeId(),
                           "consumer1",
                           "exchange",
                           "routing-key",
                           false);
    receiveMessage(*receiveChannel, id_nack.deliveryTag(), "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    rmqamqpt::BasicNack basicNack(id_nack.deliveryTag(), true);
    EXPECT_CALL(
        d_callback,
        onAsyncWrite(::testing::Pointee(MessageEq(rmqamqp::Message(
                         rmqamqpt::Method(rmqamqpt::BasicMethod(basicNack))))),
                     _))
        .WillOnce(InvokeArgument<1>());

    nackMessage(*receiveChannel, id_nack);
    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));
}

TEST_F(ReceiveChannelTests, RejectMessage)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    setupConsumer(*receiveChannel, "consumer1");
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    const uint64_t deliveryTag = 41;
    rmqt::Envelope id_reject(deliveryTag,
                             receiveChannel->lifetimeId(),
                             "consumer1",
                             "exchange",
                             "routing-key",
                             false);
    receiveMessage(*receiveChannel, id_reject.deliveryTag(), "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    rmqamqpt::BasicReject basicReject(id_reject.deliveryTag(), true);
    EXPECT_CALL(d_callback,
                onAsyncWrite(
                    ::testing::Pointee(MessageEq(rmqamqp::Message(
                        rmqamqpt::Method(rmqamqpt::BasicMethod(basicReject))))),
                    _))
        .WillOnce(InvokeArgument<1>());

    rejectMessage(*receiveChannel, id_reject);
    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));
}

TEST_F(ReceiveChannelTests, RejectMessageNoRequeue)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 41;
    rmqt::Envelope id_reject(deliveryTag,
                             receiveChannel->lifetimeId(),
                             "consumer1",
                             "exchange",
                             "routing-key",
                             false);
    receiveMessage(*receiveChannel, id_reject.deliveryTag(), "consumer1");

    rmqamqpt::BasicReject basicReject(id_reject.deliveryTag(), false);
    EXPECT_CALL(d_callback,
                onAsyncWrite(
                    ::testing::Pointee(MessageEq(rmqamqp::Message(
                        rmqamqpt::Method(rmqamqpt::BasicMethod(basicReject))))),
                    _))
        .WillOnce(InvokeArgument<1>());

    rejectMessage(*receiveChannel, id_reject, false);
    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));
}

TEST_F(ReceiveChannelTests, WrongChannelLifetimeId)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);
    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    setupConsumer(*receiveChannel, "consumer1");
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    uint64_t deliveryTag = 40;
    rmqt::Envelope id_ack(deliveryTag,
                          receiveChannel->lifetimeId(),
                          "consumer1",
                          "exchange",
                          "routing-key",
                          false);
    receiveMessage(*receiveChannel, id_ack.deliveryTag(), "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    rmqamqpt::BasicAck basicAck(id_ack.deliveryTag(), false);
    {
        InSequence s;
        EXPECT_CALL(d_callback, onAsyncWrite(_, _))
            .Times(AnyNumber())
            .WillRepeatedly(InvokeArgument<1>());
        EXPECT_CALL(d_callback,
                    onAsyncWrite(::testing::Pointee(MessageEq(
                                     rmqamqp::Message(rmqamqpt::Method(
                                         rmqamqpt::BasicMethod(basicAck))))),
                                 _))
            .Times(0);
    }

    // Re-open the channel
    EXPECT_CALL(*d_retryHandler, retry(_)).WillOnce(InvokeArgument<0>());

    // channel's lifetimeId is changed
    receiveChannel->reset(true);
    openOkReply(*receiveChannel);
    queueDeclareReply(*receiveChannel);
    receiveBasicQoSOk(*receiveChannel);
    consumerReply(*receiveChannel, "consumer1");

    ackMessage(*receiveChannel, id_ack);

    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));
}

TEST_F(ReceiveChannelTests, AckMsgsHavingDiffLifetimeIdSameDeliveryTag)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);
    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    setupConsumer(*receiveChannel, "consumer1");
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    uint64_t deliveryTag = 40;
    rmqt::Envelope id_ack(deliveryTag,
                          receiveChannel->lifetimeId(),
                          "consumer1",
                          "exchange",
                          "routing-key",
                          false);
    receiveMessage(*receiveChannel, id_ack.deliveryTag(), "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    rmqamqpt::BasicAck basicAck(id_ack.deliveryTag(), false);
    {
        InSequence s;
        EXPECT_CALL(d_callback, onAsyncWrite(_, _))
            .Times(AnyNumber())
            .WillRepeatedly(InvokeArgument<1>());
        EXPECT_CALL(d_callback,
                    onAsyncWrite(::testing::Pointee(MessageEq(
                                     rmqamqp::Message(rmqamqpt::Method(
                                         rmqamqpt::BasicMethod(basicAck))))),
                                 _))
            .Times(0);
    }

    // Re-open the channel
    EXPECT_CALL(*d_retryHandler, retry(_)).WillOnce(InvokeArgument<0>());

    // channel's lifetimeId is changed
    receiveChannel->reset(true);
    openOkReply(*receiveChannel);
    queueDeclareReply(*receiveChannel);
    receiveBasicQoSOk(*receiveChannel);
    consumerReply(*receiveChannel, "consumer1");

    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));

    rmqt::Envelope id_ack2(deliveryTag,
                           receiveChannel->lifetimeId(),
                           "consumer1",
                           "exchange",
                           "routing-key",
                           false);
    receiveMessage(*receiveChannel, id_ack2.deliveryTag(), "consumer1");
    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    ackMessage(*receiveChannel, id_ack);
    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    rmqamqpt::BasicAck basicAck2(id_ack2.deliveryTag(), false);
    EXPECT_CALL(
        d_callback,
        onAsyncWrite(::testing::Pointee(MessageEq(rmqamqp::Message(
                         rmqamqpt::Method(rmqamqpt::BasicMethod(basicAck2))))),
                     _))
        .WillOnce(InvokeArgument<1>());
    ackMessage(*receiveChannel, id_ack2);
    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));
}

TEST_F(ReceiveChannelTests, AckMessagePublishesMetric)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 40;
    rmqt::Envelope id_ack(deliveryTag,
                          receiveChannel->lifetimeId(),
                          "consumer1",
                          "exchange",
                          "routingKey",
                          false);
    receiveMessage(*receiveChannel, id_ack.deliveryTag(), "consumer1");

    ackExpectations(deliveryTag);

    EXPECT_CALL(*d_metricPublisher,
                publishDistribution(bsl::string("acknowledge_latency"), _, _));

    ackMessage(*receiveChannel, id_ack);
}

TEST_F(ReceiveChannelTests, ReceivedMsgPublishesMetric)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    EXPECT_CALL(*d_metricPublisher,
                publishCounter(bsl::string("received_messages"), 1, _));

    const uint64_t deliveryTag = 40;
    receiveMessage(*receiveChannel, deliveryTag, "consumer1");
}

MATCHER_P(HasResultTag, expected, "")
{
    for (size_t i = 0; i < arg.size(); ++i) {
        if (arg[i].first == Metrics::RESULT_TAG) {
            return arg[i].second == expected;
        }
    }
    return false;
}

/// The result name is a `const char*`, and the pair is named rather than
/// deduced: Sun's `std::pair` will not decay a string literal, so
/// `bsl::make_pair(type, "ack")` gives `second` an array type there.
typedef bsl::pair<rmqt::ConsumerAck::Type, const char*> MetricResultParam;

class MessageHandledMetricTests
: public ReceiveChannelTests,
  public ::testing::WithParamInterface<MetricResultParam> {};

TEST_P(MessageHandledMetricTests, PublishesOnePerResolution)
{
    const rmqt::ConsumerAck::Type type = GetParam().first;
    const bsl::string result(GetParam().second);

    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);
    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 40;
    const rmqt::Envelope id(deliveryTag,
                            receiveChannel->lifetimeId(),
                            "consumer1",
                            "exchange",
                            "routingKey",
                            false);
    receiveMessage(*receiveChannel, deliveryTag, "consumer1");

    // The frame itself is covered by the Ack/Nack/RejectMessage tests
    EXPECT_CALL(d_callback, onAsyncWrite(_, _))
        .WillRepeatedly(InvokeArgument<1>());

    EXPECT_CALL(*d_metricPublisher, publishCounter(_, _, _)).Times(AnyNumber());
    EXPECT_CALL(*d_metricPublisher, publishDistribution(_, _, _))
        .Times(AnyNumber());
    EXPECT_CALL(*d_metricPublisher,
                publishCounter(bsl::string("consumer_message_handled"),
                               1,
                               HasResultTag(result)));

    ackOrNackMessage(*receiveChannel, id, type);
}

RMQTESTUTIL_TESTSUITE_P(
    AllResults,
    MessageHandledMetricTests,
    ::testing::Values(MetricResultParam(rmqt::ConsumerAck::ACK, "ack"),
                      MetricResultParam(rmqt::ConsumerAck::NACK_REQUEUE_FALSE,
                                        "nack_requeue_false"),
                      MetricResultParam(rmqt::ConsumerAck::NACK_REQUEUE_TRUE,
                                        "nack_requeue_true"),
                      MetricResultParam(rmqt::ConsumerAck::REJECT_REQUEUE_FALSE,
                                        "reject_requeue_false"),
                      MetricResultParam(rmqt::ConsumerAck::REJECT_REQUEUE_TRUE,
                                        "reject_requeue_true")));

TEST_F(ReceiveChannelTests, MessageHandledMetricPublishesPerMessage)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);
    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    bsl::shared_ptr<rmqt::ConsumerAckBatch> batch =
        bsl::make_shared<rmqt::ConsumerAckBatch>();

    // Two acks and one reject, resolved in the same batch
    for (uint64_t tag = 1; tag <= 3; ++tag) {
        receiveMessage(*receiveChannel, tag, "consumer1");
        batch->addAck(
            rmqt::ConsumerAck(rmqt::Envelope(tag,
                                             receiveChannel->lifetimeId(),
                                             "consumer1",
                                             "exchange",
                                             "routingKey",
                                             false),
                              tag == 3 ? rmqt::ConsumerAck::REJECT_REQUEUE_TRUE
                                       : rmqt::ConsumerAck::ACK));
    }

    EXPECT_CALL(d_callback, onAsyncWrite(_, _))
        .WillRepeatedly(InvokeArgument<1>());

    EXPECT_CALL(*d_metricPublisher, publishCounter(_, _, _)).Times(AnyNumber());
    EXPECT_CALL(*d_metricPublisher, publishDistribution(_, _, _))
        .Times(AnyNumber());
    // One counter increment per message, never aggregated over the batch
    EXPECT_CALL(*d_metricPublisher,
                publishCounter(bsl::string("consumer_message_handled"),
                               1,
                               HasResultTag(bsl::string("ack"))))
        .Times(2);
    EXPECT_CALL(
        *d_metricPublisher,
        publishCounter(bsl::string("consumer_message_handled"),
                       1,
                       HasResultTag(bsl::string("reject_requeue_true"))));

    d_ackQueue->pushBack(batch);
    receiveChannel->consumeAckBatchFromQueue();
}

TEST_F(ReceiveChannelTests, MessageHandledMetricSkipsStaleLifetime)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);
    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 40;
    receiveMessage(*receiveChannel, deliveryTag, "consumer1");

    // Resolution for a channel generation which has since been reset. It is
    // dropped before the metric is published, so nothing is counted.
    const rmqt::Envelope stale(deliveryTag,
                               receiveChannel->lifetimeId() - 1,
                               "consumer1",
                               "exchange",
                               "routingKey",
                               false);

    EXPECT_CALL(*d_metricPublisher, publishCounter(_, _, _)).Times(AnyNumber());
    EXPECT_CALL(*d_metricPublisher, publishDistribution(_, _, _))
        .Times(AnyNumber());
    EXPECT_CALL(*d_metricPublisher,
                publishCounter(bsl::string("consumer_message_handled"), _, _))
        .Times(0);

    ackOrNackMessage(*receiveChannel, stale, rmqt::ConsumerAck::ACK);
}

TEST_F(ReceiveChannelTests, Cancel)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 88;
    receiveMessage(*receiveChannel, deliveryTag, "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));
    size_t lifetimeId = receiveChannel->lifetimeId();

    expectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();

    EXPECT_THAT(lifetimeId, Eq(receiveChannel->lifetimeId()));
    EXPECT_THAT(!!wereCancelled.tryResult(), Eq(false));

    receiveBasicCancelOk(*receiveChannel, "consumer1");

    EXPECT_THAT(!!wereCancelled.tryResult(), Eq(true));
    EXPECT_THAT(lifetimeId, Eq(receiveChannel->lifetimeId()));
    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    rmqt::Envelope env(
        deliveryTag, lifetimeId, "consumer1", "exchange", "routing-key", false);
    ackExpectations(deliveryTag);
    ackMessage(*receiveChannel, env);

    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));

    // ack a message received earlier
}

TEST_F(ReceiveChannelTests, CancelCalled2x)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 88;
    receiveMessage(*receiveChannel, deliveryTag, "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));
    size_t lifetimeId = receiveChannel->lifetimeId();

    expectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();

    EXPECT_THAT(lifetimeId, Eq(receiveChannel->lifetimeId()));
    EXPECT_THAT(!!wereCancelled.tryResult(), Eq(false));

    rmqt::Future<> wereCancelled2x = receiveChannel->cancel();

    receiveBasicCancelOk(*receiveChannel, "consumer1");

    EXPECT_THAT(!!wereCancelled.tryResult(), Eq(true));
    EXPECT_THAT(!!wereCancelled2x.tryResult(), Eq(true));
    EXPECT_THAT(lifetimeId, Eq(receiveChannel->lifetimeId()));
    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    rmqt::Envelope env(
        deliveryTag, lifetimeId, "consumer1", "exchange", "routing-key", false);
    ackExpectations(deliveryTag);
    ackMessage(*receiveChannel, env);

    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));
}

TEST_F(ReceiveChannelTests, ClientCancelDuringResume)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Start resuming
    expectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_FALSE(!!wereResumed.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Cancel before resume reply supersedes the resume
    notExpectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    EXPECT_FALSE(wereResumed.tryResult());
    EXPECT_THAT(wereResumed.tryResult().returnCode(), Ne(rmqt::TIMEOUT));

    // Complete resume and expect cancel to be sent afterwards
    expectBasicCancel();
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);

    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!wereCancelled.tryResult());

    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, ServerCancelDuringResume)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Start resuming
    expectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_FALSE(!!wereResumed.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Server sends Cancel, channel closes, and resets
    expectChannelClose();
    receiveBasicCancel(*receiveChannel, d_consumerTag);
    receiveChannel->reset();

    EXPECT_FALSE(!!wereResumed.tryResult());
    EXPECT_THAT(wereResumed.tryResult().error(),
                Eq("Consume could not be processed by the server, "
                   "due channel reset"));

    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, ClientCancelDuringPause)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Start pausing
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();

    // Start cancelling before pause reply
    notExpectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    EXPECT_FALSE(!!wereCancelled.tryResult());

    // Get cancel/pause reply - Both have same reply from broker
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);

    // Consumer gets cancelled
    EXPECT_TRUE(!!wereCancelled.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, ServerCancelDuringPause)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Start pausing
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();

    // Server sends Cancel, channel closes, and resets
    expectChannelClose();
    receiveBasicCancel(*receiveChannel, d_consumerTag);
    receiveChannel->reset();

    // Pause future fails
    EXPECT_FALSE(!!werePaused.tryResult());
    EXPECT_THAT(werePaused.tryResult().error(),
                Eq("Cancel could not be processed by the server, due channel "
                   "reset, however consumer is now in a cancelled state"));

    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, ClientCancelAfterPause)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Cancel after pause
    notExpectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    EXPECT_TRUE(!!wereCancelled.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, ServerCancelAfterPause)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Server sends Cancel, channel closes, and resets
    expectChannelClose();
    receiveBasicCancel(*receiveChannel, d_consumerTag);
    receiveChannel->reset();

    // Consumer stays paused
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, CancelFail)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);

    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    rmqt::Result<> result        = wereCancelled.tryResult();
    EXPECT_FALSE(result);
    EXPECT_THAT(result.returnCode(), Ne(rmqt::TIMEOUT));
}

TEST_F(ReceiveChannelTests, DrainRegular)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 88;
    receiveMessage(*receiveChannel, deliveryTag, "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));
    size_t lifetimeId = receiveChannel->lifetimeId();

    expectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    receiveBasicCancelOk(*receiveChannel, "consumer1");

    EXPECT_TRUE(wereCancelled.blockResult());
    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    rmqt::Future<> wereDrained = receiveChannel->drain();
    rmqt::Result<> result      = wereDrained.tryResult();
    EXPECT_FALSE(result);
    EXPECT_THAT(result.returnCode(), Eq(rmqt::TIMEOUT));

    rmqt::Envelope env(
        deliveryTag, lifetimeId, "consumer1", "exchange", "routing-key", false);

    ackExpectations(deliveryTag);
    ackMessage(*receiveChannel, env);

    EXPECT_TRUE(wereDrained.tryResult());

    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));

    result = wereDrained.tryResult();
    EXPECT_TRUE(result);
    // ack a message received earlier
}

TEST_F(ReceiveChannelTests, DrainFail)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 88;
    receiveMessage(*receiveChannel, deliveryTag, "consumer1");

    rmqt::Future<> wereDrained = receiveChannel->drain();
    rmqt::Result<> result      = wereDrained.tryResult();
    EXPECT_FALSE(result);
    EXPECT_THAT(result.returnCode(), Ne(rmqt::TIMEOUT));
}

TEST_F(ReceiveChannelTests, CancelFutureCancelledOnReset)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 88;
    receiveMessage(*receiveChannel, deliveryTag, "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    expectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    EXPECT_THAT(wereCancelled.tryResult().returnCode(), Eq(rmqt::TIMEOUT));
    receiveChannel->reset();
    EXPECT_FALSE(wereCancelled.tryResult());
    EXPECT_THAT(wereCancelled.tryResult().returnCode(), Ne(rmqt::TIMEOUT));
}

TEST_F(ReceiveChannelTests, DrainFutureCancelledOnReset)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 88;
    receiveMessage(*receiveChannel, deliveryTag, "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    expectBasicCancel();
    receiveChannel->cancel();
    receiveBasicCancelOk(*receiveChannel, "consumer1");

    rmqt::Future<> wereDrained = receiveChannel->drain();
    EXPECT_THAT(wereDrained.tryResult().returnCode(), Eq(rmqt::TIMEOUT));
    receiveChannel->reset();
    EXPECT_FALSE(wereDrained.tryResult());
    EXPECT_THAT(wereDrained.tryResult().returnCode(), Ne(rmqt::TIMEOUT));
}

TEST_F(ReceiveChannelTests, CancelFutureCancelledOnDestruct)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 88;
    receiveMessage(*receiveChannel, deliveryTag, "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    expectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    EXPECT_THAT(wereCancelled.tryResult().returnCode(), Eq(rmqt::TIMEOUT));
    receiveChannel->reset();
    EXPECT_FALSE(wereCancelled.tryResult());
    EXPECT_THAT(wereCancelled.tryResult().returnCode(), Ne(rmqt::TIMEOUT));
}

TEST_F(ReceiveChannelTests, DrainFutureCancelledOnDestruct)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, "consumer1");

    const uint64_t deliveryTag = 88;
    receiveMessage(*receiveChannel, deliveryTag, "consumer1");

    EXPECT_THAT(receiveChannel->inFlight(), Eq(1));

    expectBasicCancel();
    receiveChannel->cancel();
    receiveBasicCancelOk(*receiveChannel, "consumer1");

    rmqt::Future<> wereDrained = receiveChannel->drain();
    EXPECT_THAT(wereDrained.tryResult().returnCode(), Eq(rmqt::TIMEOUT));
    receiveChannel->reset();
    EXPECT_FALSE(wereDrained.tryResult());
    EXPECT_THAT(wereDrained.tryResult().returnCode(), Ne(rmqt::TIMEOUT));
}

TEST_F(ReceiveChannelTests, CancelConsumerBeforeTopologyConfirmed)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    openAndSendTopology(*receiveChannel);

    EXPECT_THAT(receiveChannel->state(),
                Eq(rmqamqp::Channel::DECLARING_TOPOLOGY));

    // We must not start consuming before channel is ready
    EXPECT_CALL(d_callback,
                onAsyncWrite(EXPECT_CONSUME_IS(rmqamqpt::BasicConsume(
                                 "test-queue", d_consumerTag)),
                             _))
        .Times(0);

    rmqt::Result<> result =
        receiveChannel->consume(d_queue, d_onNewMessage, d_consumerTag);

    EXPECT_TRUE(result);
    EXPECT_FALSE(receiveChannel->consumerIsActive());

    // User cancels consumer before topology confirmed by broker -- we must not
    // send Basic.Cancel because the consumer is not started
    EXPECT_CALL(
        d_callback,
        onAsyncWrite(EXPECT_CANCEL_IS(rmqamqpt::BasicCancel(d_consumerTag)), _))
        .Times(0);

    rmqt::Future<> cancelFuture = receiveChannel->cancel();

    // Now, after cancel() has been called, we expect consume() not to be called
    // when channel becomes ready
    // The remaining steps of makeReady()
    expectBasicQoS();
    queueDeclareReply(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::AWAITING_REPLY));
    receiveBasicQoSOk(*receiveChannel);
}

TEST_F(ReceiveChannelTests, CancelConsumerBeforeConsumerStarted)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);

    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    EXPECT_CALL(d_callback,
                onAsyncWrite(EXPECT_CONSUME_IS(rmqamqpt::BasicConsume(
                                 "test-queue", d_consumerTag)),
                             _))
        .WillOnce(InvokeArgument<1>());

    rmqt::Result<> result =
        receiveChannel->consume(d_queue, d_onNewMessage, d_consumerTag);

    EXPECT_TRUE(result);
    EXPECT_FALSE(receiveChannel->consumerIsActive());

    // We must not cancel the consumer before the broker sends BasicConsumeOk
    EXPECT_CALL(
        d_callback,
        onAsyncWrite(EXPECT_CANCEL_IS(rmqamqpt::BasicCancel(d_consumerTag)), _))
        .Times(0);

    rmqt::Future<> cancelFuture = receiveChannel->cancel();

    // After BasicConsumeOk is received, we want to immediately cancel the
    // consumer
    EXPECT_CALL(
        d_callback,
        onAsyncWrite(EXPECT_CANCEL_IS(rmqamqpt::BasicCancel(d_consumerTag)), _))
        .WillOnce(InvokeArgument<1>());

    receiveChannel->processReceived(rmqamqp::Message(rmqamqpt::Method(
        rmqamqpt::BasicMethod(rmqamqpt::BasicConsumeOk(d_consumerTag)))));

    receiveBasicCancelOk(*receiveChannel, d_consumerTag);

    EXPECT_FALSE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, AckBatchesInFlightDuringResetGetLocked)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    setupConsumer(*receiveChannel, "consumer1");
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    const size_t lifetime_id = receiveChannel->lifetimeId();

    bsl::shared_ptr<rmqt::ConsumerAckBatch> batch =
        bsl::make_shared<rmqt::ConsumerAckBatch>();

    {
        // Ack one

        const uint64_t deliveryTag = 40;

        rmqt::Envelope id_ack(deliveryTag,
                              receiveChannel->lifetimeId(),
                              "consumer1",
                              "exchange",
                              "routing-key",
                              false);

        batch->addAck(rmqt::ConsumerAck(id_ack, rmqt::ConsumerAck::ACK));
        d_ackQueue->pushBack(batch);
    }

    receiveChannel->reset(true);

    // This is actually a no-op, but demonstrates that this function must be
    // called after onReset for this issue to present
    receiveChannel->consumeAckBatchFromQueue();

    EXPECT_THAT(receiveChannel->lifetimeId(), Ne(lifetime_id));
    {
        // Ack two
        const uint64_t deliveryTag = 1;

        rmqt::Envelope id_ack(deliveryTag,
                              receiveChannel->lifetimeId(),
                              "consumer1",
                              "exchange",
                              "routing-key",
                              false);

        // Attempt to add another ack to ensure the AckBatch created above is
        // locked This indicates to the ConsumerImpl that it needs to create a
        // new AckBatch.
        EXPECT_THAT(
            batch->addAck(rmqt::ConsumerAck(id_ack, rmqt::ConsumerAck::ACK)),
            Eq(false));
    }

    EXPECT_THAT(receiveChannel->inFlight(), Eq(0));
}

TEST_F(ReceiveChannelTests, Pause)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    EXPECT_FALSE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, PauseDuringResume)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause before resume
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Resume start
    expectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();

    // Start pausing: supersedes the resume
    expectBasicCancel();
    werePaused = receiveChannel->pause();
    EXPECT_FALSE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
    EXPECT_THAT(wereResumed.tryResult().error(),
                Eq("Resume superseded by pause"));

    // Complete resume
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Complete pause
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, PauseDuringConsume)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));

    // Consume start
    expectBasicConsume();
    rmqt::Result<> result =
        receiveChannel->consume(d_queue, d_onNewMessage, d_consumerTag);
    EXPECT_TRUE(result);
    EXPECT_FALSE(receiveChannel->consumerIsActive());

    // Start pausing
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    EXPECT_FALSE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Complete consume
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Complete pause
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, PauseDuringPause)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Start pausing
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    EXPECT_FALSE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Pause again before first pause completes
    notExpectBasicCancel();
    rmqt::Future<> werePaused2x = receiveChannel->pause();
    EXPECT_FALSE(!!werePaused2x.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Complete pause
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_TRUE(!!werePaused2x.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, PauseAfterPause)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Pause again: already paused, so the duplicate request is refused
    notExpectBasicCancel();
    rmqt::Future<> werePaused2x = receiveChannel->pause();
    EXPECT_THAT(werePaused2x.tryResult().error(),
                Eq("Pause called on paused consumer"));
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, PauseDuringCancel)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Start cancelling
    expectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();

    // Start pausing before cancel reply
    notExpectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    EXPECT_FALSE(!!werePaused.tryResult());
    EXPECT_THAT(werePaused.tryResult().error(),
                Eq("Pause called with a cancel already in flight"));

    // Complete cancel
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);

    // Consumer gets cancelled
    EXPECT_TRUE(!!wereCancelled.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, PauseAfterCancel)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Cancel
    expectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!wereCancelled.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Pause after cancel
    notExpectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    EXPECT_FALSE(!!werePaused.tryResult());
    EXPECT_THAT(werePaused.tryResult().error(),
                Eq("Pause called with no active consumer"));

    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, PausePersistsOnReset)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Disconnect
    receiveChannel->reset();
    // Reconnect
    makeReady(*receiveChannel);

    // Still paused
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, PauseDuringReopenCompletesImmediately)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Disconnect: nothing is consuming on the broker until the channel reopens
    receiveChannel->reset();

    // Pause while reopening: there is no consume to cancel, so no CancelOk will
    // arrive and the pause must complete straight away
    notExpectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    EXPECT_TRUE(werePaused.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Reconnect paused
    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Resume is not blocked by a pause that will never complete
    expectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereResumed.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, PauseThenResumeDuringReopenDoesNotHang)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    receiveChannel->reset();

    // Host goes unhealthy, then healthy again, before the channel reopens
    receiveChannel->pause();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_THAT(wereResumed.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    // The latest request wins: the reopened channel consumes, rather than
    // waiting for the hung timer to tear down the connection
    expectBasicConsume();
    makeReady(*receiveChannel);
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(wereResumed.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, CancelAfterPauseDuringReopen)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);

    receiveChannel->reset();
    receiveChannel->pause();
    makeReady(*receiveChannel);
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Nothing is consuming on the broker, so cancel completes straight away
    notExpectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    EXPECT_TRUE(wereCancelled.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, CancelBeforeReopenAfterPauseDuringReopen)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);

    receiveChannel->reset();
    receiveChannel->pause();

    notExpectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    EXPECT_TRUE(wereCancelled.tryResult());

    // Reopening must not bring the cancelled consumer back as paused
    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_THAT(wereResumed.tryResult().error(),
                Eq("Resume called with no existing consumer"));
}

TEST_F(ReceiveChannelTests, ResumeThenPauseWhileQoSInFlight)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupPausedConsumer(*receiveChannel);
    resetAndReopenUntilQoSInFlight(*receiveChannel);

    // Resume is sent ahead of QoSOk, then a pause follows it
    expectBasicConsume();
    receiveChannel->resume();
    rmqt::Future<> werePaused = receiveChannel->pause();
    EXPECT_THAT(werePaused.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    // QoSOk must not mark the consumer paused while a consume is on the wire
    receiveBasicQoSOk(*receiveChannel);
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // ConsumeOk turns into a cancel, and CancelOk completes the pause
    expectBasicCancel();
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(werePaused.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
}

TEST_F(ReceiveChannelTests, ResumeWhileQoSInFlight)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupPausedConsumer(*receiveChannel);
    resetAndReopenUntilQoSInFlight(*receiveChannel);

    // The resume's Basic.Consume, sent ahead of QoSOk, starts the consumer
    expectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    receiveBasicQoSOk(*receiveChannel);
    EXPECT_THAT(wereResumed.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereResumed.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
}

TEST_F(ReceiveChannelTests, ResumeThenCancelWhileQoSInFlight)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupPausedConsumer(*receiveChannel);
    resetAndReopenUntilQoSInFlight(*receiveChannel);

    expectBasicConsume();
    receiveChannel->resume();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    receiveBasicQoSOk(*receiveChannel);

    // ConsumeOk turns into a cancel, and CancelOk removes the consumer
    expectBasicCancel();
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereCancelled.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
}

TEST_F(ReceiveChannelTests, PauseWhileQoSInFlightCompletesImmediately)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    resetAndReopenUntilQoSInFlight(*receiveChannel);

    notExpectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    EXPECT_TRUE(werePaused.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    receiveBasicQoSOk(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, HungConsumeOkAfterResumeWhileQoSInFlight)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupPausedConsumer(*receiveChannel);
    resetAndReopenUntilQoSInFlight(*receiveChannel);

    expectBasicConsume();
    receiveChannel->resume();
    receiveBasicQoSOk(*receiveChannel);

    // If the channel is never sent a ConsumeOk, the hung callback should be
    // called.
    const int HUNG_TIMEOUT_SECONDS = 65;
    EXPECT_CALL(d_callback, onHungTimerCallback());
    d_timerFactory->step_time(bsls::TimeInterval(HUNG_TIMEOUT_SECONDS));
}

TEST_F(ReceiveChannelTests, ResumeDuringReopen)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupPausedConsumer(*receiveChannel);
    receiveChannel->reset();

    // Resume whilst the channel is closed takes effect once it reopens
    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_THAT(wereResumed.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    expectBasicConsume();
    makeReady(*receiveChannel);
    EXPECT_THAT(wereResumed.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereResumed.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
}

TEST_F(ReceiveChannelTests, ResumeDuringReopenAfterPauseInFlightAtReset)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);

    // Pause sent, channel resets before CancelOk
    expectBasicCancel();
    receiveChannel->pause();
    receiveChannel->reset();

    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_THAT(wereResumed.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    expectBasicConsume();
    makeReady(*receiveChannel);
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereResumed.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, ResumeThenPauseDuringReopen)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupPausedConsumer(*receiveChannel);
    receiveChannel->reset();

    rmqt::Future<> wereResumed = receiveChannel->resume();
    rmqt::Future<> werePaused  = receiveChannel->pause();

    // The pause supersedes the resume before it took effect
    EXPECT_TRUE(werePaused.tryResult());
    EXPECT_FALSE(wereResumed.tryResult());
    EXPECT_THAT(wereResumed.tryResult().returnCode(), Ne(rmqt::TIMEOUT));

    notExpectBasicConsume();
    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, CancelAfterResumeDuringReopen)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupPausedConsumer(*receiveChannel);
    receiveChannel->reset();

    rmqt::Future<> wereResumed   = receiveChannel->resume();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    EXPECT_TRUE(wereCancelled.tryResult());
    EXPECT_FALSE(wereResumed.tryResult());
    EXPECT_THAT(wereResumed.tryResult().returnCode(), Ne(rmqt::TIMEOUT));

    notExpectBasicConsume();
    makeReady(*receiveChannel);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, ResumePauseResumeWhileConsumeInFlight)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupPausedConsumer(*receiveChannel);

    expectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    rmqt::Future<> werePaused  = receiveChannel->pause();
    EXPECT_THAT(wereResumed.tryResult().error(),
                Eq("Resume superseded by pause"));

    // The latest request is resume
    rmqt::Future<> wereResumed2 = receiveChannel->resume();
    EXPECT_THAT(wereResumed2.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    // ConsumeOk for the first resume: the pause still goes out, and the
    // second resume waits for it
    expectBasicCancel();
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_THAT(wereResumed2.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    expectBasicConsume();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_THAT(werePaused.tryResult().error(),
                Eq("Pause superseded by resume"));
    EXPECT_THAT(wereResumed2.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereResumed2.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
}

TEST_F(ReceiveChannelTests, ResumeAfterPauseBeforeFirstConsumeOk)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);

    expectBasicConsume();
    setupConsumerNoReply(*receiveChannel);
    rmqt::Future<> werePaused  = receiveChannel->pause();
    rmqt::Future<> wereResumed = receiveChannel->resume();

    // The ConsumeOk belongs to the consume sent before the pause, so it does
    // not complete the resume
    expectBasicCancel();
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_THAT(wereResumed.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    expectBasicConsume();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_THAT(werePaused.tryResult().error(),
                Eq("Pause superseded by resume"));

    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereResumed.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, RefusedPauseDoesNotPauseNextConsumer)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);

    expectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    rmqt::Future<> werePaused    = receiveChannel->pause();
    EXPECT_THAT(werePaused.tryResult().error(),
                Eq("Pause called with a cancel already in flight"));

    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereCancelled.tryResult());

    // A new consumer is not affected by the refused pause
    expectBasicConsume();
    setupConsumerNoReply(*receiveChannel);
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, ResumeDuringReconnectIsNotCountedAsResume)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    receiveChannel->reset();

    EXPECT_CALL(*d_metricPublisher, publishCounter(_, _, _)).Times(AnyNumber());
    EXPECT_CALL(*d_metricPublisher, publishSummary(_, _, _)).Times(AnyNumber());

    // The consumer was never paused, so a health poll landing mid-reconnect
    // is not a resume
    EXPECT_CALL(*d_metricPublisher,
                publishCounter(
                    bsl::string(rmqamqp::Metrics::CONSUMER_RESUME_TOTAL), _, _))
        .Times(0);
    EXPECT_CALL(
        *d_metricPublisher,
        publishSummary(
            bsl::string(rmqamqp::Metrics::RESUME_OPERATION_LATENCY_SECONDS),
            _,
            _))
        .Times(0);

    rmqt::Future<> wereResumed = receiveChannel->resume();

    expectBasicConsume();
    makeReady(*receiveChannel);
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereResumed.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, SupersededPauseDoesNotReportLatencyOnLaterCancel)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);

    expectBasicCancel();
    receiveChannel->pause();
    receiveChannel->resume();
    expectBasicConsume();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    EXPECT_CALL(*d_metricPublisher, publishCounter(_, _, _)).Times(AnyNumber());
    EXPECT_CALL(*d_metricPublisher, publishSummary(_, _, _)).Times(AnyNumber());
    EXPECT_CALL(
        *d_metricPublisher,
        publishSummary(
            bsl::string(rmqamqp::Metrics::PAUSE_OPERATION_LATENCY_SECONDS),
            _,
            _))
        .Times(0);

    expectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereCancelled.tryResult());
}

TEST_F(ReceiveChannelTests, CancelAfterResumeDuringPause)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);

    expectBasicCancel();
    receiveChannel->pause();
    rmqt::Future<> wereResumed = receiveChannel->resume();

    // Cancel supersedes the resume, and turns the pause into a cancel
    notExpectBasicConsume();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    EXPECT_THAT(wereResumed.tryResult().error(),
                Eq("Consumer cancelled before it could be started"));

    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereCancelled.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
}

TEST_F(ReceiveChannelTests, PauseRefusedWhilstClosingForGood)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);

    expectChannelClose();
    receiveChannel->gracefulClose();

    // The broker discards a Basic.Cancel sent after Channel.Close
    notExpectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    EXPECT_THAT(werePaused.tryResult().error(),
                Eq("Pause called on a channel that is permanently closing"));
}

TEST_F(ReceiveChannelTests, ServerCancelAfterChannelCloseSentIsDiscarded)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);

    expectChannelClose();
    receiveChannel->gracefulClose();

    EXPECT_CALL(d_callback, onAsyncWrite(_, _)).Times(0);
    receiveBasicCancel(*receiveChannel, d_consumerTag);

    EXPECT_CALL(d_callback, onPermanentlyClosed(_));
    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::ChannelMethod(rmqamqpt::ChannelCloseOk()))));
}

TEST_F(ReceiveChannelTests, ConsumeOkCrossingGracefulCloseStillCleansUp)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    EXPECT_CALL(d_callback, onAsyncWrite(_, _)).WillOnce(InvokeArgument<1>());
    setupConsumerNoReply(*receiveChannel, d_consumerTag);

    expectChannelClose();
    receiveChannel->gracefulClose();

    consumerReply(*receiveChannel, d_consumerTag);

    EXPECT_CALL(d_callback, onPermanentlyClosed(_));
    receiveChannel->processReceived(rmqamqp::Message(
        rmqamqpt::Method(rmqamqpt::ChannelMethod(rmqamqpt::ChannelCloseOk()))));
}

TEST_F(ReceiveChannelTests, ResumeRefusedWhilstClosingForGood)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);
    setupPausedConsumer(*receiveChannel);

    expectChannelClose();
    receiveChannel->gracefulClose();

    // The channel won't reopen, so the resume can't be carried out
    notExpectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_THAT(wereResumed.tryResult().error(),
                Eq("Resume called on a channel that is permanently closing"));
}

TEST_F(ReceiveChannelTests, PauseFail)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel(1);

    makeReady(*receiveChannel);

    rmqt::Future<> werePaused = receiveChannel->pause();
    rmqt::Result<> result     = werePaused.tryResult();
    EXPECT_FALSE(result);
    EXPECT_THAT(result.returnCode(), Ne(rmqt::TIMEOUT));
}

TEST_F(ReceiveChannelTests, Resume)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause before resume
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Resume
    expectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!wereResumed.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, ResumeDuringConsume)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Resume: already consuming, so the duplicate request is refused
    notExpectBasicConsume();
    rmqt::Future<> wereResumed2x = receiveChannel->resume();
    EXPECT_THAT(wereResumed2x.tryResult().error(),
                Eq("Resume called on unpaused consumer"));
    EXPECT_TRUE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, ResumeDuringResume)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause before resume
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Start resuming
    expectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_FALSE(!!wereResumed.tryResult());

    // Resume again before first resume completes
    notExpectBasicConsume();
    rmqt::Future<> wereResumed2x = receiveChannel->resume();
    EXPECT_FALSE(wereResumed2x.tryResult());

    // Complete first resume
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!wereResumed.tryResult());
    EXPECT_TRUE(!!wereResumed2x.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());
}

TEST_F(ReceiveChannelTests, ResumeAfterResume)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause before resume
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Resume
    expectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!wereResumed.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Resume again
    notExpectBasicConsume();
    rmqt::Future<> wereResumed2x = receiveChannel->resume();
    EXPECT_FALSE(wereResumed2x.tryResult());
    EXPECT_THAT(wereResumed2x.tryResult().error(),
                Eq("Resume called on unpaused consumer"));
    EXPECT_TRUE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, ResumeBeforePause)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Resume: already consuming, so the duplicate request is refused
    notExpectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_THAT(wereResumed.tryResult().error(),
                Eq("Resume called on unpaused consumer"));
    EXPECT_TRUE(receiveChannel->consumerIsActive());
}

TEST_F(ReceiveChannelTests, ResumeDuringPause)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Start pausing
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    EXPECT_FALSE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Resume before pause reply: takes effect once the pause completes
    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_THAT(wereResumed.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    expectBasicConsume();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_THAT(werePaused.tryResult().error(),
                Eq("Pause superseded by resume"));
    EXPECT_THAT(wereResumed.tryResult().returnCode(), Eq(rmqt::TIMEOUT));

    receiveBasicConsumeOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(wereResumed.tryResult());
    EXPECT_TRUE(receiveChannel->consumerIsActive());
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
}

TEST_F(ReceiveChannelTests, ResumeDuringCancel)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Start cancelling
    expectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    EXPECT_FALSE(!!wereCancelled.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Resume before cancel reply
    notExpectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_FALSE(!!wereResumed.tryResult());
    EXPECT_THAT(wereResumed.tryResult().error(),
                Eq("Resume called with a cancel already in flight"));
}

TEST_F(ReceiveChannelTests, ResumeAfterCancel)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Cancel
    expectBasicCancel();
    rmqt::Future<> wereCancelled = receiveChannel->cancel();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!wereCancelled.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_FALSE(receiveChannel->consumerIsPaused());

    // Resume
    notExpectBasicConsume();
    rmqt::Future<> wereResumed = receiveChannel->resume();
    EXPECT_FALSE(!!wereResumed.tryResult());
    EXPECT_THAT(wereResumed.tryResult().error(),
                Eq("Resume called with no existing consumer"));
}

class ReceiveChannelHungTests : public ReceiveChannelTests {};

TEST_F(ReceiveChannelHungTests, HungQoSOk)
{
    // Channel is setup
    bsl::shared_ptr<ReceiveChannel> rc = makeReceiveChannel();

    openAndSendTopology(*rc);

    // Expect that when we send the queue declare, we get a QoS message.
    expectBasicQoS();
    queueDeclareReply(*rc);

    // If the channel is never sent a QoSOk, the hung callback should be called.
    const int HUNG_TIMEOUT_SECONDS = 65;

    EXPECT_CALL(d_callback, onHungTimerCallback());
    d_timerFactory->step_time(bsls::TimeInterval(HUNG_TIMEOUT_SECONDS));
}

TEST_F(ReceiveChannelTests, NotHungQoSOkOnPause)
{
    bsl::shared_ptr<ReceiveChannel> receiveChannel = makeReceiveChannel();

    makeReady(*receiveChannel);
    setupConsumer(*receiveChannel, d_consumerTag);
    EXPECT_THAT(receiveChannel->state(), Eq(rmqamqp::Channel::READY));
    EXPECT_TRUE(receiveChannel->consumerIsActive());

    // Pause
    expectBasicCancel();
    rmqt::Future<> werePaused = receiveChannel->pause();
    receiveBasicCancelOk(*receiveChannel, d_consumerTag);
    EXPECT_TRUE(!!werePaused.tryResult());
    EXPECT_FALSE(receiveChannel->consumerIsActive());
    EXPECT_TRUE(receiveChannel->consumerIsPaused());

    // Reset
    receiveChannel->reset();

    // Recovery on pause should not trigger hung timer
    makeReady(*receiveChannel);
    const int HUNG_TIMEOUT_SECONDS = 65;
    EXPECT_CALL(d_callback, onHungTimerCallback()).Times(0);
    d_timerFactory->step_time(bsls::TimeInterval(HUNG_TIMEOUT_SECONDS));
}

TEST_F(ReceiveChannelHungTests, HungConsumeOk)
{
    // Channel is setup
    bsl::shared_ptr<ReceiveChannel> rc = makeReceiveChannel();

    makeReady(*rc);

    EXPECT_CALL(d_callback,
                onAsyncWrite(EXPECT_CONSUME_IS(rmqamqpt::BasicConsume(
                                 "test-queue", d_consumerTag)),
                             _))
        .WillOnce(InvokeArgument<1>());

    rmqt::Result<> result = rc->consume(d_queue, d_onNewMessage, d_consumerTag);

    // If the channel is never sent a ConsumeOk, the hung callback should be
    // called.
    const int HUNG_TIMEOUT_SECONDS = 65;

    EXPECT_CALL(d_callback, onHungTimerCallback());
    d_timerFactory->step_time(bsls::TimeInterval(HUNG_TIMEOUT_SECONDS));
}
