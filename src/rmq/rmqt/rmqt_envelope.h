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

#ifndef INCLUDED_RMQT_ENVELOPE
#define INCLUDED_RMQT_ENVELOPE

#include <bsl_cstdint.h>
#include <bsl_ostream.h>
#include <bsl_string.h>

namespace BloombergLP {
namespace rmqt {

namespace TransformState {
/// Outcome of undoing the transformations a producer applied to a message
///
/// NONE - nothing was undone: the message was not transformed, or the
///        consumer has no transformers, in which case a transformed message
///        is delivered as received
/// OK - all transformations were undone
/// ERROR_TRANSFORM_FAILURE - a registered transformer failed to undo its
///                           transformation, e.g. the data is corrupt
/// ERROR_TRANSFORM_UNREGISTERED - the message was transformed by a
///                                transformation this consumer has no
///                                transformer registered for
/// ERROR_TRANSFORM_INVALID_HEADER - the headers describing the applied
///                                  transformations are malformed
typedef enum {
    NONE                           = 0,
    OK                             = 1,
    ERROR_TRANSFORM_FAILURE        = 2,
    ERROR_TRANSFORM_UNREGISTERED   = 3,
    ERROR_TRANSFORM_INVALID_HEADER = 4
} Value;

/// Return the name of `value`
const char* toString(Value value);
} // namespace TransformState

/// \brief Provide a class that holds additional data about rmqt::Message.
///
///  Holds message delivery information (amqp basic deliver from
///  broker): delivery tag, routingKey, redelivery flag. Additionally provides
///  the id of the channel's lifetime (client) the message belongs to, and
///  whether the consumer's message transformations were undone.

class Envelope {
  public:
    /// \brief Envelope constructor. Only to be called by rmqcpp internals.
    ///
    /// \param deliveryTag Message delivery tag
    /// \param channelLifetimeId Identifier of channel lifetime id (increases
    ///        after every reconnection)
    /// \param consumerTag Consumer tag
    /// \param exchange AMQP exchange name
    /// \param routingKey AMQP routing key
    /// \param redelivered True if the message has been redelivered
    /// (https://www.rabbitmq.com/reliability.html#consumer-side)
    /// \param transformState Outcome of undoing the message transformations
    Envelope(uint64_t deliveryTag,
             size_t channelLifetimeId,
             const bsl::string& consumerTag,
             const bsl::string& exchange,
             const bsl::string& routingKey,
             bool redelivered,
             TransformState::Value transformState = TransformState::NONE);

    /// \brief Message delivery tag
    uint64_t deliveryTag() const { return d_deliveryTag; }

    /// \brief Identifier of channel lifetime id (increases after every
    /// reconnect)
    size_t channelLifetimeId() const { return d_channelLifetimeId; }

    /// \brief Consumer tag
    const bsl::string& consumerTag() const { return d_consumerTag; }

    /// \brief AMQP exchange name
    const bsl::string& exchange() const { return d_exchange; }

    /// \brief AMQP routing key
    const bsl::string& routingKey() const { return d_routingKey; }

    /// \brief True if the message has been redelivered
    bool redelivered() const { return d_redelivered; }

    /// \brief Outcome of undoing the consumer's message transformations. On
    /// any `TransformState::ERROR_*` value the message is as received, and
    /// the application decides whether to ack, reject or nack it.
    ///
    /// \note Such a message fails the same way when redelivered. An
    /// unresolved guard rejects with requeue, so it is redelivered until the
    /// queue's delivery-limit, if one is set, unless resolved, e.g. with
    /// `reject(false)` to dead-letter or drop it.
    TransformState::Value transformState() const { return d_transformState; }

  private:
    uint64_t d_deliveryTag;
    size_t d_channelLifetimeId;
    bsl::string d_consumerTag;
    bsl::string d_exchange;
    bsl::string d_routingKey;
    bool d_redelivered;
    TransformState::Value d_transformState;
};

bsl::ostream& operator<<(bsl::ostream& os, const rmqt::Envelope& envelope);

} // namespace rmqt
} // namespace BloombergLP

#endif
