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

// rmqamqp_receivechannel.h
#ifndef INCLUDED_RMQAMQP_RECEIVECHANNEL_H
#define INCLUDED_RMQAMQP_RECEIVECHANNEL_H

//@PURPOSE: Receive (from server direction) AMQP Channel

//@CLASSES: ReceiveChannel
//
//@AUTHOR: whoy1
//
/// Usage Examples
///--------------
// TBD
//..
//..

// Includes
#include <rmqamqp_channel.h>
#include <rmqamqp_message.h>
#include <rmqamqp_messagestore.h>
#include <rmqamqp_multipleackhandler.h>
#include <rmqio_serializedframe.h>
#include <rmqt_consumerackbatch.h>
#include <rmqt_consumerconfig.h>
#include <rmqt_envelope.h>
#include <rmqt_future.h>
#include <rmqt_queue.h>
#include <rmqt_result.h>
#include <rmqt_topology.h>

#include <bsl_functional.h>
#include <bsl_memory.h>
#include <bsl_unordered_map.h>
#include <bsl_utility.h>
#include <bsl_vector.h>
#include <bsls_keyword.h>
#include <bsls_timeinterval.h>

namespace BloombergLP {
namespace rmqamqp {

//=======
// Class ReceiveChannel
//=======

class ReceiveChannel : public Channel {
  public:
    typedef bsl::function<void(const rmqt::Message&, const rmqt::Envelope&)>
        MessageCallback;

    // Constructor
    /// @param topology
    /// @param frameSender to facilitate sending frames
    /// @param retryHandler
    /// @param metricPublisher
    /// @param consumerConfig includes prefetch count etc
    /// @param vhost virtual host to set the receive channel on
    /// @param ackQueue
    ReceiveChannel(
        const rmqt::Topology& topology,
        const Channel::AsyncWriteCallback& frameSender,
        const bsl::shared_ptr<rmqio::RetryHandler>& retryHandler,
        const bsl::shared_ptr<rmqp::MetricPublisher>& metricPublisher,
        const rmqt::ConsumerConfig& consumerConfig,
        const bsl::string& vhost,
        const bsl::shared_ptr<rmqt::ConsumerAckQueue>& ackQueue,
        const bsl::shared_ptr<rmqio::Timer>& hungProgressTimer,
        const HungChannelCallback& connErrorCb,
        const PermanentlyClosedCallback& onPermanentlyClosed,
        const bool channelPausedOnOpen);

    const rmqt::ConsumerConfig& consumerConfig() const;

    /// validates the queue handle references a queue in the channel topology,
    // starts the consumer (basic.consume) on that queue, with consumer tag
    // passed in, to the MessageCallback, sets the channel QoS to prefetch value
    virtual rmqt::Result<> consume(const rmqt::QueueHandle&,
                                   const MessageCallback& onNewMessage,
                                   const bsl::string& consumerTag = "");

    /// Resumes the paused consumer on the channel at the next opportunity:
    /// immediately if the channel is ready, otherwise once it reopens or a
    /// pause in flight completes.
    /// returns Future that will resolve when ConsumeOk received from server
    virtual rmqt::Future<> resume();

    virtual ~ReceiveChannel() BSLS_KEYWORD_OVERRIDE;

    virtual void consumeAckBatchFromQueue();

    /// Returns true if there is an active consumer for the channel
    virtual bool consumerIsActive() const;

    /// Returns true if the consumer is in paused state
    virtual bool consumerIsPaused() const;

    /// Cancels the active consumer on the channel
    /// returns Future that will resolve when CancelOk received from server
    virtual rmqt::Future<> cancel();

    /// Pauses the active consumer on the channel
    /// returns Future that will resolve when CancelOk received from server,
    /// or immediately if the consumer is not consuming on the server (e.g.
    /// whilst the channel is reopening)
    virtual rmqt::Future<> pause();

    /// If the channel is in a cancelled state, waits for number of the
    /// messages in the message store to reach 0 before resolving the future,
    /// if the channel is not in a cancelled state then the Future will resolve
    /// immediately with an error result
    virtual rmqt::Future<> drain();

    size_t inFlight() const BSLS_KEYWORD_OVERRIDE
    {
        return d_messageStore.count();
    }

    size_t lifetimeId() const BSLS_KEYWORD_OVERRIDE
    {
        return d_messageStore.lifetimeId();
    }

    bsl::string channelDebugName() const BSLS_KEYWORD_OVERRIDE;

    virtual MessageStore<rmqt::Message>::MessageList
    getMessagesOlderThan(const bdlt::Datetime& cutoffTime) const;

  protected:
    void onOpen() BSLS_KEYWORD_OVERRIDE;

  private:
    class Consumer;
    void processBasicMethod(const rmqamqpt::BasicMethod& basic)
        BSLS_KEYWORD_OVERRIDE;
    void processMessage(const rmqt::Message& message) BSLS_KEYWORD_OVERRIDE;
    void processOversizeMessage(const OversizeMessage& message)
        BSLS_KEYWORD_OVERRIDE;

    void onReset() BSLS_KEYWORD_OVERRIDE;
    void processFailures() BSLS_KEYWORD_OVERRIDE;
    void restartConsumers();
    void failPendingResume(const bsl::string& reason);
    void invalidConsumerError(const bsl::string& consumerTag);
    void removeSingleMessageFromStore(uint64_t deliveryTag);
    void removeMultipleMessagesFromStore(uint64_t deliveryTag);
    void removeMessagesFromStore(uint64_t deliveryTag, bool multiple);
    void sendAck(uint64_t deliveryTag, bool multiple = false);
    void
    sendNack(uint64_t deliveryTag, bool requeue = true, bool multiple = false);
    /// basic.reject has no `multiple` field, so this always resolves a single
    /// delivery
    void sendReject(uint64_t deliveryTag, bool requeue = true);
    void sendAckOrNack(const rmqamqpt::BasicMethod& basicMethod,
                       uint64_t deliveryTag,
                       bool multiple);
    static void
    onAckOrNackWritten(const bsl::weak_ptr<ReceiveChannel>& weakSelf,
                       size_t ackLifetimeId,
                       uint64_t deliveryTag,
                       bool multiple);

    const char* channelType() const BSLS_KEYWORD_OVERRIDE;

  private:
    ReceiveChannel(const ReceiveChannel& copy) BSLS_KEYWORD_DELETED;
    ReceiveChannel& operator=(const ReceiveChannel&) BSLS_KEYWORD_DELETED;

    /// Get tags including vhost, consumer tag, and queue name
    bsl::vector<bsl::pair<bsl::string, bsl::string> > getMetricTags() const;

    rmqt::ConsumerConfig d_consumerConfig;
    bsl::shared_ptr<Consumer> d_consumer;
    bslma::ManagedPtr<rmqamqpt::BasicDeliver> d_nextMessage;
    rmqamqp::MessageStore<rmqt::Message> d_messageStore;
    bsl::shared_ptr<rmqt::ConsumerAckQueue> d_ackQueue;
    MultipleAckHandler d_multipleAckHandler;
    bslma::ManagedPtr<rmqt::Future<>::Pair> d_consumeFuturePair;
    bslma::ManagedPtr<rmqt::Future<>::Pair> d_cancelFuturePair;
    bslma::ManagedPtr<rmqt::Future<>::Maker> d_drainFuture;
    bool d_channelPausedOnOpen;
    bsls::TimeInterval d_pauseStartTime;
    bsls::TimeInterval d_resumeStartTime;

    /// Metric tags for Metrics::CONSUMER_MESSAGE_HANDLED, indexed by
    /// rmqt::ConsumerAck::Type. Built once in the constructor so that
    /// resolving a delivery, which happens per message on the event loop
    /// thread, allocates nothing.
    bsl::vector<bsl::vector<bsl::pair<bsl::string, bsl::string> > >
        d_messageHandledTags;

    /// Held rather than converted from Metrics::CONSUMER_MESSAGE_HANDLED on
    /// every publish: it is too long for the short-string optimisation, so
    /// each conversion would allocate
    bsl::string d_messageHandledMetricName;
};

} // namespace rmqamqp
} // namespace BloombergLP
#endif
