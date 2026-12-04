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

// rmqamqp_receivechannel.cpp   -*-C++-*-
#include <rmqamqp_receivechannel.h>

#include <rmqamqp_framer.h>
#include <rmqamqp_metrics.h>
#include <rmqamqpt_basicconsume.h>
#include <rmqamqpt_basicdeliver.h>
#include <rmqamqpt_basicqos.h>
#include <rmqt_consumerack.h>
#include <rmqt_consumerackbatch.h>
#include <rmqt_envelope.h>
#include <rmqt_fieldvalue.h>
#include <rmqt_properties.h>

#include <ball_log.h>
#include <bdlf_bind.h>
#include <bdlt_currenttime.h>
#include <bsls_assert.h>
#include <bsls_systemtime.h>

#include <bsl_algorithm.h>
#include <bsl_map.h>
#include <bsl_optional.h>
#include <bsl_string.h>
#include <bsl_utility.h>
#include <bsl_vector.h>

namespace BloombergLP {
namespace rmqamqp {

namespace {
BALL_LOG_SET_NAMESPACE_CATEGORY("RMQAMQP.RECEIVECHANNEL")
using bdlf::PlaceHolders::_1;
using bdlf::PlaceHolders::_2;
using bdlf::PlaceHolders::_3;

/// Publish latency metric if start time is valid (non-zero).
/// Calculates elapsed time from start time to now and publishes as a
/// summary metric, then resets the start time to zero.
void publishLatencyIfTracked(
    bsls::TimeInterval* startTime,
    const bsl::string& metricName,
    rmqp::MetricPublisher* metricPublisher,
    const bsl::vector<bsl::pair<bsl::string, bsl::string> >& tags)
{
    if (startTime->totalSecondsAsDouble() > 0.0) {
        const bsls::TimeInterval endTime =
            bsls::SystemTime::nowMonotonicClock();
        const double latencySeconds =
            (endTime - *startTime).totalSecondsAsDouble();
        metricPublisher->publishSummary(metricName, latencySeconds, tags);
        *startTime = bsls::TimeInterval();
    }
}

/// Value for Metrics::RESULT_TAG describing how a message was resolved.
/// Deliberately has no `default` case, so that adding an
/// rmqt::ConsumerAck::Type without naming it here is a compiler warning.
const char* resultName(rmqt::ConsumerAck::Type type)
{
    switch (type) {
        case rmqt::ConsumerAck::ACK:
            return "ack";
        case rmqt::ConsumerAck::NACK_REQUEUE_FALSE:
            return "nack_requeue_false";
        case rmqt::ConsumerAck::NACK_REQUEUE_TRUE:
            return "nack_requeue_true";
        case rmqt::ConsumerAck::REJECT_REQUEUE_FALSE:
            return "reject_requeue_false";
        case rmqt::ConsumerAck::REJECT_REQUEUE_TRUE:
            return "reject_requeue_true";
    }

    return "unknown";
}

/// Number of distinct rmqt::ConsumerAck::Type values
const size_t HANDLED_RESULT_COUNT = rmqt::ConsumerAck::REJECT_REQUEUE_TRUE + 1;

} // namespace

class ReceiveChannel::Consumer {
  public:
    enum State {
        NOT_CONSUMING,
        STARTING,
        CONSUMING,
        PAUSING,
        PAUSED,
        CANCELLING,
        CANCELLED,
    };
    bsl::optional<rmqamqpt::BasicMethod>
    consume(const rmqt::ConsumerConfig& consumerConfig);
    bsl::optional<rmqamqpt::BasicMethod> consumeOk();
    void process(const rmqt::Message& message,
                 const rmqamqpt::BasicDeliver& deliver,
                 size_t lifetimeId);

    /// Signal the server to stop delivering
    bsl::optional<rmqamqpt::BasicMethod> cancel(const bool pause = false);

    /// Server acknowledged cancel
    void cancelOk();

    ~Consumer();

    Consumer(const bsl::shared_ptr<rmqt::Queue>& queue,
             const MessageCallback& onNewMessage,
             const bsl::string& tag,
             const bool channelPausedOnOpen);

    /// True unless NOT_CONSUMING. A channel reset returns a consumer to
    /// NOT_CONSUMING, and one created paused starts PAUSED, so this does not
    /// mean the consumer has ever consumed.
    bool isStarted() const;
    bool isNotConsuming() const;
    bool isStarting() const;
    bool isActive() const;
    bool isPaused() const;
    bool isPausing() const;
    bool isCancelling() const;

    void handleCancelAfterPause();
    void setPaused();

    bool shouldRestart() const;
    bool canPause() const;

    void reset();

    const bsl::string& consumerTag() const;
    const bsl::string& queueName() const;

  private:
    State d_state;
    bsl::string d_tag;
    bsl::shared_ptr<rmqt::Queue> d_queue;
    MessageCallback d_onNewMessage;
};

ReceiveChannel::Consumer::Consumer(const bsl::shared_ptr<rmqt::Queue>& queue,
                                   const MessageCallback& onNewMessage,
                                   const bsl::string& consumerTag,
                                   const bool channelPausedOnOpen)
: d_state(channelPausedOnOpen ? PAUSED : NOT_CONSUMING)
, d_tag(consumerTag)
, d_queue(queue)
, d_onNewMessage(onNewMessage)
{
}

void ReceiveChannel::Consumer::reset()
{
    if (shouldRestart()) {
        d_state = NOT_CONSUMING;
    }
}

bsl::optional<rmqamqpt::BasicMethod> ReceiveChannel::Consumer::consumeOk()
{
    bsl::optional<rmqamqpt::BasicMethod> method;

    if (d_state == STARTING) {
        d_state = CONSUMING;
    }
    else if (d_state == CANCELLING) {
        // Consumer has been cancelled since sending Basic.Consume
        BALL_LOG_INFO
            << "Received ConsumeOk for a cancelled consumer, cancelling";
        method = rmqamqpt::BasicCancel(d_tag);
    }
    else if (d_state == PAUSING) {
        // Consumer has been paused since sending Basic.Consume
        BALL_LOG_INFO << "Received ConsumeOk for a paused consumer, pausing";
        method = rmqamqpt::BasicCancel(d_tag);
    }
    else {
        BALL_LOG_ERROR << "Unexpected ConsumeOK, consumer-tag:  " << d_tag
                       << ", state: " << d_state << ", ignoring";
    }

    return method;
}

const bsl::string& ReceiveChannel::Consumer::consumerTag() const
{
    return d_tag;
}

const bsl::string& ReceiveChannel::Consumer::queueName() const
{
    return d_queue->name();
}

bool ReceiveChannel::Consumer::isStarted() const
{
    return d_state != NOT_CONSUMING;
}

bool ReceiveChannel::Consumer::isNotConsuming() const
{
    return d_state == NOT_CONSUMING;
}

bool ReceiveChannel::Consumer::isStarting() const
{
    return d_state == STARTING;
}

bool ReceiveChannel::Consumer::isActive() const { return d_state == CONSUMING; }

bool ReceiveChannel::Consumer::isPaused() const { return d_state == PAUSED; }

bool ReceiveChannel::Consumer::isPausing() const { return d_state == PAUSING; }

bool ReceiveChannel::Consumer::isCancelling() const
{
    return d_state == CANCELLING;
}

void ReceiveChannel::Consumer::handleCancelAfterPause()
{
    switch (d_state) {
        case PAUSING:
            BALL_LOG_TRACE
                << "Transitioning consumer from PAUSING to CANCELLING: "
                << d_tag;
            d_state = CANCELLING;
            break;
        case PAUSED:
            BALL_LOG_TRACE
                << "Transitioning consumer from PAUSED to CANCELLED: " << d_tag;
            d_state = CANCELLED;
            break;
        default:
            BALL_LOG_WARN << "Cancel not received after pause, ignoring for "
                          << d_tag << " in state " << d_state;
            break;
    }
}

void ReceiveChannel::Consumer::setPaused() { d_state = PAUSED; }

bool ReceiveChannel::Consumer::shouldRestart() const
{
    return d_state < CANCELLING;
}

bool ReceiveChannel::Consumer::canPause() const { return d_state <= CONSUMING; }

void ReceiveChannel::Consumer::process(const rmqt::Message& msg,
                                       const rmqamqpt::BasicDeliver& deliver,
                                       size_t lifetimeId)
{
    d_onNewMessage(msg,
                   rmqt::Envelope(deliver.deliveryTag(),
                                  lifetimeId,
                                  deliver.consumerTag(),
                                  deliver.exchange(),
                                  deliver.routingKey(),
                                  deliver.redelivered()));
}

namespace {

rmqt::FieldTable
getBasicConsumeArguments(const rmqt::ConsumerConfig& consumerConfig)
{
    rmqt::FieldTable arguments;

    bsl::optional<int64_t> consumerPriority = consumerConfig.consumerPriority();
    if (consumerPriority) {
        arguments["x-priority"] = rmqt::FieldValue(consumerPriority.value());
    }

    return arguments;
}

} // namespace

bsl::optional<rmqamqpt::BasicMethod>
ReceiveChannel::Consumer::consume(const rmqt::ConsumerConfig& consumerConfig)
{
    bsl::optional<rmqamqpt::BasicMethod> method;

    if (d_state != NOT_CONSUMING && d_state != PAUSED) {
        BALL_LOG_ERROR << "Consume called in state " << d_state << ", ignoring";
        return method;
    }

    BALL_LOG_INFO << (d_state == PAUSED ? "Resuming" : "Starting")
                  << " consumer: " << d_tag
                  << " for queue: " << d_queue->name();

    d_state = STARTING;

    const bool noLocal = false;
    const bool noAck   = false;
    const bool exclusive =
        consumerConfig.exclusiveFlag() == rmqt::Exclusive::ON;
    const bool noWait = false;

    method = rmqamqpt::BasicConsume(d_queue->name(),
                                    d_tag,
                                    getBasicConsumeArguments(consumerConfig),
                                    noLocal,
                                    noAck,
                                    exclusive,
                                    noWait);

    return method;
}

bsl::optional<rmqamqpt::BasicMethod>
ReceiveChannel::Consumer::cancel(const bool pause)
{
    bsl::optional<rmqamqpt::BasicMethod> method;

    if (!pause && d_state == PAUSING) {
        BALL_LOG_WARN << "Cancel called in PAUSING state, queue: "
                      << queueName();
        d_state = CANCELLING;
    }

    if (pause && d_state == NOT_CONSUMING) {
        // No Basic.Consume has been sent (e.g. the channel is reopening), so
        // there is nothing to cancel and no CancelOk will arrive
        BALL_LOG_INFO << "Pausing consumer: " << d_tag
                      << " which is not consuming, queue: " << queueName();
        d_state = PAUSED;
        return method;
    }

    if (d_state != CONSUMING) {
        BALL_LOG_WARN << (pause ? "Pause" : "Cancel")
                      << " called in state other than CONSUMING. State: "
                      << d_state << ", queue: " << queueName();

        // Consumer was cancelled/paused before it was started
        // It will be cancelled/paused when consumeOk is received
        d_state = pause ? PAUSING : CANCELLING;
        return method;
    }

    BALL_LOG_INFO << (pause ? "Pausing" : "Cancelling")
                  << " consumer: " << d_tag
                  << " for queue: " << d_queue->name();
    method = rmqamqpt::BasicCancel(d_tag);

    d_state = pause ? PAUSING : CANCELLING;
    return method;
}

void ReceiveChannel::Consumer::cancelOk()
{
    switch (d_state) {
        case CANCELLING:
            d_state = CANCELLED;
            break;
        case PAUSING:
            d_state = PAUSED;
            break;
        default:
            BALL_LOG_ERROR
                << "Received CancelOk without sending Cancel consumer: ["
                << d_tag << "]";
            break;
    }
}

ReceiveChannel::Consumer::~Consumer() {}

// Constructor
ReceiveChannel::ReceiveChannel(
    const rmqt::Topology& topology,
    const AsyncWriteCallback& messageSender,
    const bsl::shared_ptr<rmqio::RetryHandler>& retryHandler,
    const bsl::shared_ptr<rmqp::MetricPublisher>& metricPublisher,
    const rmqt::ConsumerConfig& consumerConfig,
    const bsl::string& vhost,
    const bsl::shared_ptr<rmqt::ConsumerAckQueue>& ackQueue,
    const bsl::shared_ptr<rmqio::Timer>& hungProgressTimer,
    const HungChannelCallback& connErrorCb,
    const PermanentlyClosedCallback& onPermanentlyClosed,
    const bool channelPausedOnOpen)
: Channel(topology,
          messageSender,
          retryHandler,
          metricPublisher,
          vhost,
          hungProgressTimer,
          connErrorCb,
          onPermanentlyClosed)
, d_consumerConfig(consumerConfig)
, d_consumer()
, d_nextMessage()
, d_messageStore()
, d_ackQueue(ackQueue)
, d_multipleAckHandler(
      bdlf::BindUtil::bind(&ReceiveChannel::sendAck, this, _1, _2),
      bdlf::BindUtil::bind(&ReceiveChannel::sendNack, this, _1, _2, _3),
      bdlf::BindUtil::bind(&ReceiveChannel::sendReject, this, _1, _2))
, d_consumeFuturePair()
, d_cancelFuturePair()
, d_drainFuture()
, d_channelPausedOnOpen(channelPausedOnOpen)
, d_pauseStartTime()
, d_resumeStartTime()
, d_messageHandledTags()
, d_messageHandledMetricName(Metrics::CONSUMER_MESSAGE_HANDLED)
{
    d_messageHandledTags.reserve(HANDLED_RESULT_COUNT);
    for (size_t type = 0; type < HANDLED_RESULT_COUNT; ++type) {
        bsl::vector<bsl::pair<bsl::string, bsl::string> > tags =
            getMetricTags();
        tags.push_back(
            bsl::make_pair(bsl::string(Metrics::RESULT_TAG),
                           bsl::string(resultName(
                               static_cast<rmqt::ConsumerAck::Type>(type)))));
        d_messageHandledTags.push_back(tags);
    }
}

const rmqt::ConsumerConfig& ReceiveChannel::consumerConfig() const
{
    return d_consumerConfig;
}

void ReceiveChannel::onOpen()
{
    if (d_channelPausedOnOpen) {
        BALL_LOG_INFO << "Channel will be opened in paused state";
    }

    BALL_LOG_TRACE << "Setting Prefetch: " << d_consumerConfig.prefetchCount();
    d_hungProgressTimer->reset(
        bsls::TimeInterval(Channel::k_HUNG_CHANNEL_TIMER_SEC));
    writeMessage(Message(rmqamqpt::Method(rmqamqpt::BasicMethod(
                     rmqamqpt::BasicQoS(d_consumerConfig.prefetchCount())))),
                 AWAITING_REPLY);
}

void ReceiveChannel::onReset()
{
    d_nextMessage.reset();
    d_pauseStartTime  = bsls::TimeInterval();
    d_resumeStartTime = bsls::TimeInterval();
    d_multipleAckHandler.reset();

    // Drop and lock all pending acknowledgement batches
    // This reduces the number of 'Ignoring ack/nack for a channel which is
    // closed' alerts by just eliminating the acks.
    typedef bsl::vector<bsl::shared_ptr<rmqt::ConsumerAckBatch> >
        AckBatchVector;

    AckBatchVector clearedAcknowledgements;
    d_ackQueue->removeAll(&clearedAcknowledgements);
    for (AckBatchVector::iterator it = clearedAcknowledgements.begin();
         it != clearedAcknowledgements.end();
         ++it) {
        (*it)->lock();
    }

    // processFailures() clears d_messageStore;

    if (d_consumer) {
        if (d_consumer->isPaused()) {
            d_channelPausedOnOpen = true;
            BALL_LOG_TRACE << "On reset, keeping the consumer in paused state "
                              "so it can be resumed later ";
        }
        else if (d_consumer->shouldRestart()) {
            BALL_LOG_TRACE << "Resetting consumer";
            d_consumer->reset();
        }
        else {
            BALL_LOG_WARN << "Clearing Consumer in Cancelling/Cancelled State";
            d_consumer.reset();
        }
    }
    if (d_consumeFuturePair) {
        d_consumeFuturePair->first(
            rmqt::Result<>("Consume could not be processed by the server, "
                           "due channel reset"));
        d_consumeFuturePair.reset();
    }
    if (d_cancelFuturePair) {
        d_cancelFuturePair->first(
            rmqt::Result<>("Cancel could not be processed by the server, "
                           "due channel reset, "
                           "however consumer is now in a cancelled state"));
        d_cancelFuturePair.reset();
    }
    if (d_drainFuture) {
        (*d_drainFuture)(
            rmqt::Result<>("ReceiveChannel reset before it was Fully Drained"));
        d_drainFuture.reset();
    }
}

rmqt::Result<> ReceiveChannel::consume(const rmqt::QueueHandle& queue,
                                       const MessageCallback& onNewMessage,
                                       const bsl::string& consumerTag)
{
    bsl::shared_ptr<rmqt::Queue> queuePtr = queue.lock();

    if (!queuePtr) {
        return rmqt::Result<>("QueueHandle expired", 1);
    }

    BSLS_ASSERT(!d_consumer);

    d_consumer = bsl::make_shared<Consumer>(
        queuePtr, onNewMessage, consumerTag, d_channelPausedOnOpen);

    if (d_consumer->isPaused()) {
        BALL_LOG_INFO << "Consume called on paused channel, consumerTag: "
                      << consumerTag << ", awaiting resume";
        return rmqt::Result<>();
    }

    if (state() == READY || state() == AWAITING_REPLY) {
        restartConsumers();
    }
    else {
        BALL_LOG_TRACE << "Consume called before channel ready, consumertag: "
                       << consumerTag << " pending";
    }
    // send consume off to server

    return rmqt::Result<>();
}

rmqt::Future<> ReceiveChannel::resume()
{
    if (isPermanentlyClosing()) {
        return rmqt::Future<>(rmqt::Result<>(
            "Resume called on a channel that is permanently closing"));
    }

    if (d_consumer && !d_consumer->shouldRestart()) {
        return rmqt::Future<>(
            rmqt::Result<>("Resume called with a cancel already in flight"));
    }

    if (d_consumeFuturePair) {
        BALL_LOG_WARN << "Resume called with a resume already in flight";
        return d_consumeFuturePair->second;
    }

    if (!d_consumer) {
        // A consumer added later starts consuming
        d_channelPausedOnOpen = false;
        return rmqt::Future<>(
            rmqt::Result<>("Resume called with no existing consumer"));
    }

    if (d_consumer->isActive() || d_consumer->isStarting()) {
        return rmqt::Future<>(
            rmqt::Result<>("Resume called on unpaused consumer"));
    }

    // From here the resume is accepted, and takes effect at the next
    // opportunity. Only count it if it undoes a pause, rather than landing
    // whilst a consumer that was never paused reconnects.
    const bool wasPaused = d_channelPausedOnOpen || d_consumer->isPaused() ||
                           d_consumer->isPausing();
    d_channelPausedOnOpen = false;

    if (wasPaused) {
        // Track resume start time and increment counter
        d_resumeStartTime = bsls::SystemTime::nowMonotonicClock();
        d_metricPublisher->publishCounter(
            Metrics::CONSUMER_RESUME_TOTAL, 1.0, getMetricTags());
    }

    d_consumeFuturePair =
        bslma::ManagedPtrUtil::makeManaged<rmqt::Future<>::Pair>(
            rmqt::Future<>::make());

    if (d_consumer->isPaused()) {
        if (state() == READY || state() == AWAITING_REPLY) {
            restartConsumers();
        }
        else {
            BALL_LOG_TRACE << "Resume called before channel ready, "
                              "consumertag: "
                           << d_consumer->consumerTag()
                           << ", consuming once the channel reopens";
            d_consumer->reset();
        }
    }
    else if (d_consumer->isNotConsuming() &&
             (state() == READY || state() == AWAITING_REPLY)) {
        restartConsumers();
    }
    // Otherwise the consumer is NOT_CONSUMING, and is started when the channel
    // reopens, or PAUSING, and is restarted when CancelOk arrives

    return d_consumeFuturePair->second;
}

ReceiveChannel::~ReceiveChannel()
{
    if (d_consumeFuturePair) {
        d_consumeFuturePair->first(
            rmqt::Result<>("ReceiveChannel Shut Down Before ConsumeOk "
                           "Received, consumer not started"));
        d_consumeFuturePair.reset();
    }
    if (d_cancelFuturePair) {
        d_cancelFuturePair->first(
            rmqt::Result<>("ReceiveChannel Shut Down Before CancelOk Received, "
                           "outstanding Acks/Nacks will not be processed"));
        d_cancelFuturePair.reset();
    }
    if (d_drainFuture) {
        (*d_drainFuture)(rmqt::Result<>(
            "ReceiveChannel Shut Down Before Fully Drained (outstanding "
            "messages that should have been acked weren't"));
        d_drainFuture.reset();
    }
}

void ReceiveChannel::consumeAckBatchFromQueue()
{
    if (d_ackQueue->length() == 0) {
        BALL_LOG_ERROR << "Ack queue is empty";
        return;
    }

    bsl::shared_ptr<rmqt::ConsumerAckBatch> batch = d_ackQueue->popFront();
    bsl::vector<rmqt::ConsumerAck>& acks          = batch->lock();

    if (state() == CHANNEL_CLOSE_SENT || state() == CLOSED) {
        BALL_LOG_WARN << "Ignoring " << acks.size()
                      << " ack/nacks for a channel which is closing.";
        return;
    }

    bsl::vector<rmqt::ConsumerAck>::iterator valid = acks.begin();
    for (bsl::vector<rmqt::ConsumerAck>::iterator it = valid; it < acks.end();
         ++it) {
        if (it->envelope().channelLifetimeId() == lifetimeId()) {
            d_metricPublisher->publishCounter(d_messageHandledMetricName,
                                              1,
                                              d_messageHandledTags[it->type()]);

            // Avoid unnecessary copying to the same vector index
            if (it != valid) {
                (*valid) = (*it);
            }
            ++valid;
        }
        else {
            BALL_LOG_WARN << "Ignoring ack/nack for a channel which is "
                             "closed. Delivery tag: "
                          << it->envelope().deliveryTag()
                          << ", message channel lifetime id: "
                          << it->envelope().channelLifetimeId()
                          << ", current channel lifetime id: " << lifetimeId()
                          << ". This happens when the connection drops while a "
                             "message is being processed. The broker will "
                             "safely redeliver the message.";
        }
    }
    acks.erase(valid, acks.end());

    d_multipleAckHandler.process(acks);
}

bool ReceiveChannel::consumerIsActive() const
{
    return d_consumer && d_consumer->isActive();
}

bool ReceiveChannel::consumerIsPaused() const
{
    return d_consumer && d_consumer->isPaused();
}

rmqt::Future<> ReceiveChannel::cancel()
{
    failPendingResume("Consumer cancelled before it could be started");

    if (d_cancelFuturePair) {
        if (d_consumer->isPausing()) {
            BALL_LOG_WARN << "Cancel called with a pause already in "
                             "flight";

            // If consumer is pausing, we can just turn that into a cancel.
            // When the pause completes, consumer will be in a cancelled state.
            // Consumer will be reset by the cancelOk processing.
            d_consumer->handleCancelAfterPause();
        }
        else {
            BALL_LOG_WARN << "Cancel called with a cancel already in "
                             "flight";
        }
        return d_cancelFuturePair->second;
    }

    if (!d_consumer) {
        return rmqt::Future<>(
            rmqt::Result<>("Cancel called with no active consumer"));
    }

    if (d_consumer->isPaused()) {
        // Consumer is already cancelled, just transition to cancelled state
        d_consumer->handleCancelAfterPause();
    }
    else if (d_consumer->isStarted()) {
        d_cancelFuturePair =
            bslma::ManagedPtrUtil::makeManaged<rmqt::Future<>::Pair>(
                rmqt::Future<>::make());

        bsl::optional<rmqamqpt::BasicMethod> method = d_consumer->cancel();

        if (method) {
            writeMessage(Message(rmqamqpt::Method(method.value())),
                         AWAITING_REPLY);
        }
        return d_cancelFuturePair->second;
    }

    d_consumer.reset();
    return rmqt::Future<>(rmqt::Result<>());
}

rmqt::Future<> ReceiveChannel::pause()
{
    if (isPermanentlyClosing()) {
        return rmqt::Future<>(rmqt::Result<>(
            "Pause called on a channel that is permanently closing"));
    }

    if (d_consumer && !d_consumer->shouldRestart()) {
        return rmqt::Future<>(
            rmqt::Result<>("Pause called with a cancel already in flight"));
    }

    d_channelPausedOnOpen = true;
    failPendingResume("Resume superseded by pause");

    if (d_cancelFuturePair) {
        BALL_LOG_WARN << "Pause called with a pause already in flight";
        return d_cancelFuturePair->second;
    }

    if (!d_consumer) {
        return rmqt::Future<>(
            rmqt::Result<>("Pause called with no active consumer"));
    }

    if (d_consumer->canPause()) {
        d_metricPublisher->publishCounter(
            Metrics::CONSUMER_PAUSE_TOTAL, 1.0, getMetricTags());

        const bool pause                            = true;
        bsl::optional<rmqamqpt::BasicMethod> method = d_consumer->cancel(pause);

        if (d_consumer->isPaused()) {
            // Nothing was consuming on the broker, so the pause has already
            // taken effect
            return rmqt::Future<>(rmqt::Result<>());
        }

        // Track pause start time
        d_pauseStartTime = bsls::SystemTime::nowMonotonicClock();

        d_cancelFuturePair =
            bslma::ManagedPtrUtil::makeManaged<rmqt::Future<>::Pair>(
                rmqt::Future<>::make());

        if (method) {
            writeMessage(Message(rmqamqpt::Method(method.value())),
                         AWAITING_REPLY);
        }
        return d_cancelFuturePair->second;
    }

    return rmqt::Future<>(rmqt::Result<>("Pause called on paused consumer"));
}

rmqt::Future<> ReceiveChannel::drain()
{
    rmqt::Future<>::Pair future = rmqt::Future<>::make();
    if (!d_consumer) {
        if (d_messageStore.count() > 0) {
            d_drainFuture =
                bslma::ManagedPtrUtil::makeManaged<rmqt::Future<>::Maker>(
                    future.first);
        }
        else {
            future.first(rmqt::Result<>());
        }
    }
    else if (!d_drainFuture) {
        future.first(
            rmqt::Result<>("drain() called, but consumer not cancelled"));
    }
    else {
        future.first(rmqt::Result<>("Calling drain() 2x is unsupported"));
    }
    return future.second;
}

MessageStore<rmqt::Message>::MessageList
ReceiveChannel::getMessagesOlderThan(const bdlt::Datetime& cutoffTime) const
{
    return d_messageStore.getMessagesOlderThan(cutoffTime);
}

void ReceiveChannel::processBasicMethod(const rmqamqpt::BasicMethod& basic)
{
    if (!(state() == READY || state() == AWAITING_REPLY)) {
        BALL_LOG_WARN << "Unexpected BasicMethod [" << basic
                      << "] whilst in state: " << state();
    }
    switch (basic.methodId()) {
        case rmqamqpt::BasicDeliver::METHOD_ID: {
            if (d_nextMessage) {
                BALL_LOG_ERROR
                    << "Expecting Content, got another deliver, have: "
                    << *d_nextMessage
                    << ", got: " << basic.the<rmqamqpt::BasicDeliver>();
                close(rmqamqpt::Constants::UNEXPECTED_FRAME,
                      "Expected Content");
            }
            else {
                BALL_LOG_TRACE << "Deliver: "
                               << basic.the<rmqamqpt::BasicDeliver>();
                d_nextMessage =
                    bslma::ManagedPtrUtil::makeManaged<rmqamqpt::BasicDeliver>(
                        basic.the<rmqamqpt::BasicDeliver>());
            }

        } break;
        case rmqamqpt::BasicConsumeOk::METHOD_ID: {
            if (d_consumer &&
                d_consumer->consumerTag() ==
                    basic.the<rmqamqpt::BasicConsumeOk>().consumerTag()) {

                d_hungProgressTimer->cancel();

                bsl::optional<rmqamqpt::BasicMethod> method =
                    d_consumer->consumeOk();
                if (method) {
                    writeMessage(Message(rmqamqpt::Method(method.value())),
                                 AWAITING_REPLY);
                }

                // A resume requested after a pause waits for the pause's
                // CancelOk and the Basic.Consume that follows it
                if (d_consumeFuturePair && d_consumer->isActive()) {
                    // Publish resume latency
                    publishLatencyIfTracked(
                        &d_resumeStartTime,
                        Metrics::RESUME_OPERATION_LATENCY_SECONDS,
                        d_metricPublisher.get(),
                        getMetricTags());

                    d_consumeFuturePair->first(rmqt::Result<>());
                    d_consumeFuturePair.reset();
                }
            }
            else {
                invalidConsumerError(
                    basic.the<rmqamqpt::BasicConsumeOk>().consumerTag());
            }

            if (state() != READY) {
                if (consumerIsActive()) {
                    ready();
                }
            }
        } break;
        case rmqamqpt::BasicQoSOk::METHOD_ID: {
            if (d_consumer) {
                if (d_channelPausedOnOpen && d_consumer->isNotConsuming()) {
                    d_consumer->setPaused();
                }

                if (d_consumer->isPaused()) {
                    // we've paused, so cancel the timer and wait for a resume
                    // and mark the channel ready
                    d_hungProgressTimer->cancel();
                    ready();
                }
                else if (d_consumer->isNotConsuming()) {
                    // we've restarted, we already have a callback so can
                    // declare consumer
                    restartConsumers();
                }
                // Otherwise a resume issued whilst the QoS was in flight has
                // already sent Basic.Consume, and its reply will mark the
                // channel ready
            }
            else {
                // This is the first connection, or recovery from connection
                // drop during pause, we don't have a callback
                // registered so need to wait for the consume() call.
                ready();
            }
        } break;
        case rmqamqpt::BasicCancel::METHOD_ID: {
            if (d_consumer &&
                d_consumer->consumerTag() ==
                    basic.the<rmqamqpt::BasicCancel>().consumerTag()) {
                BALL_LOG_WARN << "Consumer cancelled by broker: "
                              << d_consumer->consumerTag();
                close(rmqamqpt::Constants::REPLY_SUCCESS,
                      "Closing Channel due to consumer cancel");
            }
            else {
                invalidConsumerError(
                    basic.the<rmqamqpt::BasicCancel>().consumerTag());
            }
        } break;
        case rmqamqpt::BasicCancelOk::METHOD_ID: {
            if (d_consumer &&
                d_consumer->consumerTag() ==
                    basic.the<rmqamqpt::BasicCancelOk>().consumerTag()) {
                d_consumer->cancelOk();

                // A resume requested whilst the pause was in flight
                const bool resumeRequested =
                    d_consumer->isPaused() && !d_channelPausedOnOpen;

                if (d_consumer->isPaused()) {
                    BALL_LOG_INFO << "Pausing Consumer: "
                                  << d_consumer->consumerTag();
                }
                else {
                    BALL_LOG_INFO << "Stopping Consumer: "
                                  << d_consumer->consumerTag();
                    // Reset the consumer if it is not paused
                    // so it can be restarted with new tag
                    d_consumer.reset();
                }

                if (d_consumeFuturePair && !resumeRequested) {
                    d_consumeFuturePair->first(
                        rmqt::Result<>("Consumer cancelled before it could be "
                                       "started"));
                    d_consumeFuturePair.reset();
                }
                if (d_cancelFuturePair && resumeRequested) {
                    d_pauseStartTime = bsls::TimeInterval();
                    d_cancelFuturePair->first(
                        rmqt::Result<>("Pause superseded by resume"));
                    d_cancelFuturePair.reset();
                }
                if (d_cancelFuturePair) {
                    // Publish pause latency
                    publishLatencyIfTracked(
                        &d_pauseStartTime,
                        Metrics::PAUSE_OPERATION_LATENCY_SECONDS,
                        d_metricPublisher.get(),
                        getMetricTags());

                    d_cancelFuturePair->first(rmqt::Result<>());
                    d_cancelFuturePair.reset();
                }

                // Ensure any waitForReady() futures are resolved before we
                // enter the fully cancelled state
                ready();

                if (resumeRequested) {
                    restartConsumers();
                }
            }
            else {
                invalidConsumerError(
                    basic.the<rmqamqpt::BasicCancelOk>().consumerTag());
            }
        } break;
        default:
            BALL_LOG_ERROR << "Received not implemented basic method: "
                           << basic;
    }
}

void ReceiveChannel::processMessage(const rmqt::Message& message)
{
    if (!d_nextMessage) {
        BALL_LOG_ERROR << "Unexpected Content";
        close(rmqamqpt::Constants::UNEXPECTED_FRAME, "Expected BasicDeliver");
    }
    else {
        if (!d_messageStore.insert(d_nextMessage->deliveryTag(), message)) {
            close(rmqamqpt::Constants::NOT_ALLOWED, "Duplicate DeliveryTag");
        }
        else {
            if (d_consumer &&
                d_consumer->consumerTag() == d_nextMessage->consumerTag()) {

                d_metricPublisher->publishCounter(
                    "received_messages", 1, getMetricTags());

                d_consumer->process(message, *d_nextMessage, lifetimeId());
                d_nextMessage.reset();
            }
            else {
                close(rmqamqpt::Constants::NOT_FOUND, "Invalid ConsumerTag");
            }
        }
    }
}

void ReceiveChannel::processOversizeMessage(const OversizeMessage& message)
{
    if (!d_nextMessage) {
        BALL_LOG_ERROR << "Unexpected Content";
        close(rmqamqpt::Constants::UNEXPECTED_FRAME, "Expected BasicDeliver");
        return;
    }

    const uint64_t deliveryTag = d_nextMessage->deliveryTag();
    if (!d_messageStore.insert(
            deliveryTag,
            rmqt::Message(bsl::make_shared<bsl::vector<uint8_t> >(),
                          message.properties()))) {
        close(rmqamqpt::Constants::NOT_ALLOWED, "Duplicate DeliveryTag");
        return;
    }

    if (!d_consumer ||
        d_consumer->consumerTag() != d_nextMessage->consumerTag()) {
        close(rmqamqpt::Constants::NOT_FOUND, "Invalid ConsumerTag");
        return;
    }

    BALL_LOG_ERROR << "Rejecting delivery " << deliveryTag
                   << " without requeue on " << channelDebugName()
                   << ": content body of size " << message.bodySize()
                   << " exceeds the maximum of "
                   << Framer::maxContentBodySize();
    d_metricPublisher->publishCounter(
        "oversized_messages_rejected", 1, getMetricTags());

    bsl::vector<rmqt::ConsumerAck> acks(
        1,
        rmqt::ConsumerAck(rmqt::Envelope(deliveryTag,
                                         lifetimeId(),
                                         d_nextMessage->consumerTag(),
                                         d_nextMessage->exchange(),
                                         d_nextMessage->routingKey(),
                                         d_nextMessage->redelivered()),
                          rmqt::ConsumerAck::REJECT_REQUEUE_FALSE));
    d_nextMessage.reset();
    d_multipleAckHandler.process(acks);
}

void ReceiveChannel::failPendingResume(const bsl::string& reason)
{
    if (d_consumeFuturePair) {
        d_resumeStartTime = bsls::TimeInterval();
        d_consumeFuturePair->first(rmqt::Result<>(reason));
        d_consumeFuturePair.reset();
    }
}

void ReceiveChannel::restartConsumers()
{
    if (d_consumer) {
        bsl::optional<rmqamqpt::BasicMethod> method =
            d_consumer->consume(d_consumerConfig);

        if (method) {
            d_hungProgressTimer->reset(
                bsls::TimeInterval(Channel::k_HUNG_CHANNEL_TIMER_SEC));

            writeMessage(Message(rmqamqpt::Method(method.value())),
                         AWAITING_REPLY);
        }
        else {
            BALL_LOG_WARN << "Consumer does not want to be restarted. Queue: "
                          << d_consumer->queueName();
        }
    }
}

void ReceiveChannel::invalidConsumerError(const bsl::string& consumerTag)
{
    BALL_LOG_ERROR << "Received ConsumerTag for unknown Consumer: ["
                   << consumerTag << "]";
    close(rmqamqpt::Constants::NO_CONSUMERS,
          "Bad Consumer Tag: " + consumerTag);
}

void ReceiveChannel::removeSingleMessageFromStore(uint64_t deliveryTag)
{
    rmqt::Message msg;
    bdlt::Datetime insertTime;
    bool success = d_messageStore.remove(deliveryTag, &msg, &insertTime);

    if (!success) {
        BALL_LOG_ERROR << "Tried to remove message not present in the "
                          "message store. Delivery tag: "
                       << deliveryTag;
        return;
    }

    d_metricPublisher->publishDistribution(
        "acknowledge_latency",
        (bdlt::CurrentTime::utc() - insertTime).totalSecondsAsDouble(),
        getMetricTags());
}

void ReceiveChannel::removeMultipleMessagesFromStore(uint64_t deliveryTag)
{
    MessageStore<rmqt::Message>::MessageList removedMessages =
        d_messageStore.removeUntil(deliveryTag);

    for (MessageStore<rmqt::Message>::MessageList::iterator it =
             removedMessages.begin();
         it != removedMessages.end();
         it++) {
        bdlt::Datetime insertTime = it->second.second;
        d_metricPublisher->publishDistribution(
            "acknowledge_latency",
            (bdlt::CurrentTime::utc() - insertTime).totalSecondsAsDouble(),
            getMetricTags());
    }
}

void ReceiveChannel::removeMessagesFromStore(uint64_t deliveryTag,
                                             bool multiple)
{
    if (multiple) {
        removeMultipleMessagesFromStore(deliveryTag);
    }
    else {
        removeSingleMessageFromStore(deliveryTag);
    }
    if (!d_messageStore.count() && d_drainFuture) {
        (*d_drainFuture)(rmqt::Result<>());
    }
}

void ReceiveChannel::sendAck(uint64_t deliveryTag, bool multiple)
{
    sendAckOrNack(
        rmqamqpt::BasicMethod(rmqamqpt::BasicAck(deliveryTag, multiple)),
        deliveryTag,
        multiple);
}

void ReceiveChannel::sendNack(uint64_t deliveryTag, bool requeue, bool multiple)
{
    sendAckOrNack(rmqamqpt::BasicMethod(
                      rmqamqpt::BasicNack(deliveryTag, requeue, multiple)),
                  deliveryTag,
                  multiple);
}

void ReceiveChannel::sendReject(uint64_t deliveryTag, bool requeue)
{
    sendAckOrNack(
        rmqamqpt::BasicMethod(rmqamqpt::BasicReject(deliveryTag, requeue)),
        deliveryTag,
        false);
}

void ReceiveChannel::sendAckOrNack(const rmqamqpt::BasicMethod& basicMethod,
                                   uint64_t deliveryTag,
                                   bool multiple)
{
    const bsl::weak_ptr<ReceiveChannel> weakSelf =
        bsl::static_pointer_cast<ReceiveChannel>(weak_from_this().lock());

    writeMessage(Message(rmqamqpt::Method(basicMethod)),
                 bdlf::BindUtil::bind(&ReceiveChannel::onAckOrNackWritten,
                                      weakSelf,
                                      lifetimeId(),
                                      deliveryTag,
                                      multiple));
}

void ReceiveChannel::onAckOrNackWritten(
    const bsl::weak_ptr<ReceiveChannel>& weakSelf,
    size_t ackLifetimeId,
    uint64_t deliveryTag,
    bool multiple)
{
    bsl::shared_ptr<ReceiveChannel> self = weakSelf.lock();
    if (!self) {
        BALL_LOG_TRACE << "Ack/nack write completed after channel destroyed";
        return;
    }

    if (self->lifetimeId() != ackLifetimeId) {
        BALL_LOG_DEBUG << "Ignoring ack/nack written in channel lifetime "
                       << ackLifetimeId << ", current lifetime is "
                       << self->lifetimeId()
                       << ". Delivery tag: " << deliveryTag;
        return;
    }

    self->removeMessagesFromStore(deliveryTag, multiple);
}

void ReceiveChannel::processFailures()
{
    const size_t nFailedMsg = d_messageStore.count();
    MessageStore<rmqt::Message> failures;

    // This increments the d_messageStore lifetime which is critical
    // for ensuring stale delivered message ack/nacks are ignored
    d_messageStore.swap(failures);

    if (nFailedMsg > 0) {
        BALL_LOG_INFO
            << nFailedMsg
            << " messages were un-acked at disconnection. These will be "
               "re-delivered by the broker";
    }
}

const char* ReceiveChannel::channelType() const { return "Consumer"; }

bsl::vector<bsl::pair<bsl::string, bsl::string> >
ReceiveChannel::getMetricTags() const
{
    return d_vhostTags;
}

bsl::string ReceiveChannel::channelDebugName() const
{
    bsl::string consumerSummary;
    if (d_consumer) {
        consumerSummary = "Queue: " + d_consumer->queueName() +
                          " Consumer Tag: " + d_consumer->consumerTag() + " ";
    }
    else {
        consumerSummary = "No Consumer ";
    }

    return "Consumer Channel: " + consumerSummary + bsl::to_string(inFlight()) +
           " in-flight messages";
}

} // namespace rmqamqp
} // namespace BloombergLP
