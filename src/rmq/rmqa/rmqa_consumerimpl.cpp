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

#include <rmqa_messageguard.h>
#include <rmqamqp_receivechannel.h>
#include <rmqio_eventloop.h>
#include <rmqp_consumer.h>
#include <rmqp_messageguard.h>
#include <rmqp_messagetransformer.h>
#include <rmqt_envelope.h>
#include <rmqt_message.h>
#include <rmqt_messageinternal.h>
#include <rmqt_queue.h>
#include <rmqt_result.h>
#include <rmqt_topologyupdate.h>

#include <ball_log.h>

#include <bdlf_bind.h>
#include <bsl_memory.h>
#include <bsl_set.h>
#include <bsl_string.h>
#include <bsl_vector.h>
#include <bslmt_lockguard.h>
#include <bslmt_mutex.h>

namespace BloombergLP {
namespace rmqa {
namespace {
BALL_LOG_SET_NAMESPACE_CATEGORY("RMQA.CONSUMERIMPL")

/// Return the name of a transformation with a marker header in `headers`
/// which is not in `listed`, or an empty string if there is none
bsl::string findUnlistedMarker(const rmqt::FieldTable& headers,
                               const bsl::set<bsl::string>& listed)
{
    const bsl::string prefix(rmqp::TransformHeader::k_MARKER_PREFIX);
    for (rmqt::FieldTable::const_iterator it = headers.begin();
         it != headers.end();
         ++it) {
        // A transformation's own headers are `sdk.transform.<name>.<header>`.
        // Names can not contain '.', so those are never markers, whatever
        // their value.
        if (it->first.size() > prefix.size() &&
            it->first.compare(0, prefix.size(), prefix) == 0 &&
            it->first.find('.', prefix.size()) == bsl::string::npos) {
            const bsl::string name = it->first.substr(prefix.size());
            if (listed.find(name) == listed.end()) {
                return name;
            }
        }
    }
    return bsl::string();
}

/// Return the names in the `order` header value, in application order
bsl::vector<bsl::string> splitOrder(const bsl::string& order)
{
    bsl::vector<bsl::string> names;
    size_t start = 0;
    for (;;) {
        const size_t pos =
            order.find(rmqp::TransformHeader::k_SEPARATOR, start);
        if (pos == bsl::string::npos) {
            names.push_back(order.substr(start));
            return names;
        }
        names.push_back(order.substr(start, pos - start));
        start = pos + 1;
    }
}
} // namespace

ConsumerImpl::Factory::~Factory() {}

bsl::shared_ptr<ConsumerImpl> ConsumerImpl::Factory::create(
    const bsl::shared_ptr<rmqamqp::ReceiveChannel>& channel,
    rmqt::QueueHandle queue,
    const bsl::shared_ptr<ConsumerFunc>& onMessage,
    const bsl::string& consumerTag,
    bdlmt::ThreadPool& threadPool,
    rmqio::EventLoop& eventLoop,
    const bsl::shared_ptr<rmqt::ConsumerAckQueue>& ackQueue,
    const bsl::vector<bsl::shared_ptr<rmqp::MessageTransformer> >& transformers)
    const
{
    return bsl::shared_ptr<ConsumerImpl>(
        new ConsumerImpl(channel,
                         queue,
                         onMessage,
                         consumerTag,
                         threadPool,
                         eventLoop,
                         ackQueue,
                         bsl::make_shared<rmqa::MessageGuard::Factory>(),
                         transformers));
}

ConsumerImpl::ConsumerImpl(
    const bsl::shared_ptr<rmqamqp::ReceiveChannel>& channel,
    rmqt::QueueHandle queue,
    const bsl::shared_ptr<rmqp::Consumer::ConsumerFunc>& onMessage,
    const bsl::string& consumerTag,
    bdlmt::ThreadPool& threadPool,
    rmqio::EventLoop& eventLoop,
    const bsl::shared_ptr<rmqt::ConsumerAckQueue>& ackQueue,
    const bsl::shared_ptr<rmqa::MessageGuard::Factory>& guardFactory,
    const bsl::vector<bsl::shared_ptr<rmqp::MessageTransformer> >& transformers)
: d_consumerTag(consumerTag)
, d_queue(queue)
, d_onMessage(onMessage)
, d_threadPool(threadPool)
, d_eventLoop(eventLoop)
, d_ackQueue(ackQueue)
, d_ackBatch()
, d_ackMessageMutex()
, d_channel(channel)
, d_guardFactory(guardFactory)
, d_transformers(transformers)
, d_onNewAckBatch(
      bdlf::BindUtil::bind(&rmqamqp::ReceiveChannel::consumeAckBatchFromQueue,
                           d_channel))
, d_messageGuardCb()
{
}

ConsumerImpl::~ConsumerImpl()
{
    BALL_LOG_INFO << "Consumer shutting down: " << d_channel->inFlight()
                  << " messages in flight";

    d_eventLoop.post(
        bdlf::BindUtil::bind(&rmqamqp::Channel::gracefulClose, d_channel));
}

rmqt::Result<> ConsumerImpl::start()
{
    rmqt::Result<> result =
        d_channel->consume(d_queue,
                           bdlf::BindUtil::bind(&ConsumerImpl::handleMessage,
                                                weak_from_this(),
                                                bsl::ref(d_threadPool),
                                                bdlf::PlaceHolders::_1,
                                                bdlf::PlaceHolders::_2),
                           d_consumerTag);

    d_messageGuardCb = bdlf::BindUtil::bind(&ConsumerImpl::messageGuardCb,
                                            weak_from_this(),
                                            bdlf::PlaceHolders::_1);

    return result;
}

void ConsumerImpl::handleMessage(
    const bsl::weak_ptr<ConsumerImpl>& consumerWeakPtr,
    bdlmt::ThreadPool& threadPool,
    const rmqt::Message& message,
    const rmqt::Envelope& envelope)
{
    using bdlf::PlaceHolders::_1;

    int rc = threadPool.enqueueJob(bdlf::BindUtil::bind(
        &threadPoolHandleMessage, consumerWeakPtr, message, envelope));

    if (rc != 0) {
        BALL_LOG_ERROR << "Couldn't enqueue thread pool job for " << message
                       << " (return code " << rc
                       << "). This message will NEVER be delivered to the "
                          "application and won't ever be acknowledged.";
    }
}

rmqt::Future<> ConsumerImpl::cancel()
{
    return rmqt::FutureUtil::flatten<void>(d_eventLoop.postF<rmqt::Future<> >(
        bdlf::BindUtil::bind(&rmqamqp::ReceiveChannel::cancel, d_channel)));
}

rmqt::Future<> ConsumerImpl::drain()
{
    return rmqt::FutureUtil::flatten<void>(d_eventLoop.postF<rmqt::Future<> >(
        bdlf::BindUtil::bind(&rmqamqp::ReceiveChannel::drain, d_channel)));
}

rmqt::Result<> ConsumerImpl::cancelAndDrain(const bsls::TimeInterval& timeout)
{
    bsl::function<rmqt::Future<>()> fn =
        bdlf::BindUtil::bind(&rmqp::Consumer::drain, this);
    rmqt::Future<> done =
        cancel().thenFuture<void>(rmqt::FutureUtil::propagateError<void>(fn));
    return timeout == bsls::TimeInterval(0) ? done.blockResult()
                                            : done.waitResult(timeout);
}

rmqt::Future<>
ConsumerImpl::updateTopologyAsync(const rmqt::TopologyUpdate& topologyUpdate)
{
    return rmqt::FutureUtil::flatten<void>(d_eventLoop.postF<rmqt::Future<> >(
        bdlf::BindUtil::bind(&rmqamqp::ReceiveChannel::updateTopology,
                             d_channel,
                             topologyUpdate)));
}

void ConsumerImpl::ackMessage(const rmqt::ConsumerAck& ack)
{
    // this method is executed by consumer threadpool workers and needs to be
    // thread-safe
    bslmt::LockGuard<bslmt::Mutex> guard(&d_ackMessageMutex);

    if (!d_ackBatch || !d_ackBatch->addAck(ack)) {
        d_ackBatch = bsl::make_shared<rmqt::ConsumerAckBatch>();
        if (!d_ackBatch->addAck(ack)) {
            BALL_LOG_ERROR << "Newly-created consumer ack batch already locked "
                           << ack.envelope().deliveryTag();
        }
        d_ackQueue->pushBack(d_ackBatch);
        d_eventLoop.post(d_onNewAckBatch);
    }
}

bsl::shared_ptr<rmqp::MessageTransformer>
ConsumerImpl::findTransformer(const bsl::string& name) const
{
    for (bsl::vector<bsl::shared_ptr<rmqp::MessageTransformer> >::const_iterator
             it = d_transformers.begin();
         it != d_transformers.end();
         ++it) {
        if ((*it)->name() == name) {
            return *it;
        }
    }
    return bsl::shared_ptr<rmqp::MessageTransformer>();
}

rmqt::TransformState::Value
ConsumerImpl::unpackTransformations(rmqt::Message& dstMessage,
                                    const rmqt::Message& srcMessage)
{
    rmqt::Properties properties = srcMessage.properties();
    if (!properties.headers) {
        dstMessage = srcMessage;
        return rmqt::TransformState::NONE;
    }

    const rmqt::FieldTable::const_iterator orderIt =
        properties.headers->find(rmqp::TransformHeader::k_ORDER);
    if (orderIt == properties.headers->end()) {
        if (!findUnlistedMarker(*properties.headers, bsl::set<bsl::string>())
                 .empty()) {
            BALL_LOG_ERROR << "Transformation marker header without the "
                           << rmqp::TransformHeader::k_ORDER << " header";
            return rmqt::TransformState::ERROR_TRANSFORM_INVALID_HEADER;
        }
        dstMessage = srcMessage;
        return rmqt::TransformState::NONE;
    }
    if (!orderIt->second.is<bsl::string>()) {
        BALL_LOG_ERROR << "Invalid " << rmqp::TransformHeader::k_ORDER
                       << " header: expected a string";
        return rmqt::TransformState::ERROR_TRANSFORM_INVALID_HEADER;
    }

    // Trust the header only if a producer could have written it
    const bsl::vector<bsl::string> names =
        splitOrder(orderIt->second.the<bsl::string>());
    const rmqt::Result<> valid = rmqp::TransformHeader::validateNames(names);
    if (!valid) {
        BALL_LOG_ERROR << "Invalid " << rmqp::TransformHeader::k_ORDER
                       << " header '" << orderIt->second.the<bsl::string>()
                       << "': " << valid.error();
        return rmqt::TransformState::ERROR_TRANSFORM_INVALID_HEADER;
    }
    const bsl::string unlisted = findUnlistedMarker(
        *properties.headers, bsl::set<bsl::string>(names.begin(), names.end()));
    if (!unlisted.empty()) {
        BALL_LOG_ERROR << unlisted
                       << " has a marker header but is not listed in the "
                       << rmqp::TransformHeader::k_ORDER << " header";
        return rmqt::TransformState::ERROR_TRANSFORM_INVALID_HEADER;
    }
    for (bsl::vector<bsl::string>::const_iterator it = names.begin();
         it != names.end();
         ++it) {
        if (properties.headers->find(rmqp::TransformHeader::markerHeader(
                *it)) == properties.headers->end()) {
            BALL_LOG_ERROR << *it
                           << " is listed as a message transformation but its "
                              "marker header is missing";
            return rmqt::TransformState::ERROR_TRANSFORM_INVALID_HEADER;
        }
    }

    bsl::shared_ptr<bsl::vector<uint8_t> > rawData =
        bsl::make_shared<bsl::vector<uint8_t> >(srcMessage.payload(),
                                                srcMessage.payload() +
                                                    srcMessage.payloadSize());

    // Undo the last applied first
    for (bsl::vector<bsl::string>::const_reverse_iterator it = names.rbegin();
         it != names.rend();
         ++it) {
        const bsl::string& name = *it;

        const bsl::shared_ptr<rmqp::MessageTransformer> transformer =
            findTransformer(name);
        if (!transformer) {
            BALL_LOG_ERROR << "No transformer registered to undo " << name;
            return rmqt::TransformState::ERROR_TRANSFORM_UNREGISTERED;
        }

        const rmqt::Result<> r =
            transformer->inverseTransform(rawData, properties);
        if (!r) {
            BALL_LOG_ERROR << "Inverse transformation " << name
                           << " failed: " << r.error();
            return rmqt::TransformState::ERROR_TRANSFORM_FAILURE;
        }
        properties.headers->erase(rmqp::TransformHeader::markerHeader(name));
    }

    properties.headers->erase(rmqp::TransformHeader::k_ORDER);
    dstMessage = rmqt::MessageInternal::rebuild(
        rawData, properties, rmqt::MessageInternal::guid(srcMessage));
    return rmqt::TransformState::OK;
}

void ConsumerImpl::threadPoolHandleMessage(
    const bsl::weak_ptr<ConsumerImpl>& consumerWeakPtr,
    const rmqt::Message& message,
    const rmqt::Envelope& envelope)
{
    bsl::shared_ptr<ConsumerImpl> consumer = consumerWeakPtr.lock();

    if (!consumer) {
        BALL_LOG_WARN << "Ignoring new message as Consumer is shutting down: "
                      << message << " " << envelope;
        return;
    }

    // A consumer without transformers delivers messages as received
    const bool unpack = consumer->d_transformers.size() > 0;

    rmqt::Message untransformedMsg;
    rmqt::TransformState::Value transformState = rmqt::TransformState::NONE;
    if (unpack) {
        transformState =
            consumer->unpackTransformations(untransformedMsg, message);
        if (transformState != rmqt::TransformState::NONE &&
            transformState != rmqt::TransformState::OK) {
            BALL_LOG_ERROR << "Failed to undo transformations to " << message
                           << ": "
                           << rmqt::TransformState::toString(transformState);
            // Deliver the message as received, flagged on the envelope
            untransformedMsg = message;
        }
    }
    const rmqt::Message& realMsg = unpack ? untransformedMsg : message;

    const rmqt::Envelope deliveredEnvelope(envelope.deliveryTag(),
                                           envelope.channelLifetimeId(),
                                           envelope.consumerTag(),
                                           envelope.exchange(),
                                           envelope.routingKey(),
                                           envelope.redelivered(),
                                           transformState);

    using bdlf::PlaceHolders::_1;

    bslma::ManagedPtr<rmqa::MessageGuard> guard(
        consumer->d_guardFactory->create(realMsg,
                                         deliveredEnvelope,
                                         consumer->d_messageGuardCb,
                                         consumer.ptr()));

    BALL_LOG_DEBUG << "Delivering: " << *guard << " to client";

    (*consumer->d_onMessage)(*guard);

    BALL_LOG_DEBUG << "Processed: " << *guard << " from client";
}

void ConsumerImpl::messageGuardCb(
    const bsl::weak_ptr<ConsumerImpl>& consumerPtr,
    const rmqt::ConsumerAck& ack)
{
    bsl::shared_ptr<ConsumerImpl> consumer = consumerPtr.lock();

    if (!consumer) {
        BALL_LOG_WARN << "Consumer has been destructed. " << ack.envelope();
        return;
    }

    consumer->ackMessage(ack);
}

} // namespace rmqa
} // namespace BloombergLP
