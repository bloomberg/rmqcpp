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

#include <rmqamqp_channelmap.h>

#include <rmqamqp_channel.h>
#include <rmqamqp_sendchannel.h>
#include <rmqt_future.h>
#include <rmqt_result.h>
#include <rmqtestutil_mockchannel.t.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <bsl_cstdint.h>
#include <bsl_memory.h>

using namespace BloombergLP;
using namespace ::testing;

namespace {
ACTION_P3(RemoveFromMap, map, channelId, channel)
{
    map->removeChannelIfAssociated(channelId, *channel);
}
} // namespace

TEST(ChannelMap, GetAvailableIdWhenEmpty)
{
    rmqamqp::ChannelMap map;

    EXPECT_THAT(map.assignId(), Eq(1));
}

TEST(ChannelMap, GetAvailableIdWhenNotEmpty)
{
    rmqamqp::ChannelMap map;

    EXPECT_THAT(map.assignId(), Eq(1));
    EXPECT_THAT(map.assignId(), Eq(2));
}

TEST(ChannelMap, GetAvailableIdReuse)
{
    rmqamqp::ChannelMap map;
    EXPECT_THAT(map.assignId(), Eq(1));
    bsl::shared_ptr<rmqamqp::SendChannel> emptyChannel;

    map.associateChannel(1, emptyChannel);
    map.removeChannel(1);

    EXPECT_THAT(map.assignId(), Eq(1));
}

TEST(ChannelMap, ResetCallPlusRemoveDoesNotCall)
{
    rmqamqp::ChannelMap map;
    EXPECT_THAT(map.assignId(), Eq(1));
    bsl::shared_ptr<rmqtestutil::MockSendChannel> channel =
        bsl::make_shared<rmqtestutil::MockSendChannel>();

    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(channel));

    EXPECT_CALL(*channel, reset(false));
    map.resetAll();

    map.removeChannel(1);

    // Do not expect call
    map.resetAll();
}

TEST(ChannelMap, ResetAllToleratesRemoval)
{
    rmqamqp::ChannelMap map;
    EXPECT_THAT(map.assignId(), Eq(1));
    EXPECT_THAT(map.assignId(), Eq(2));
    bsl::shared_ptr<rmqtestutil::MockSendChannel> first =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    bsl::shared_ptr<rmqtestutil::MockSendChannel> second =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(first));
    map.associateChannel(2, bsl::shared_ptr<rmqamqp::SendChannel>(second));

    EXPECT_CALL(*first, reset(_)).WillOnce(RemoveFromMap(&map, 1, first.get()));
    EXPECT_CALL(*second, reset(_))
        .WillOnce(RemoveFromMap(&map, 2, second.get()));

    map.resetAll();

    EXPECT_THAT(map.getSendChannels(), IsEmpty());
}

TEST(ChannelMap, OpenCall)
{
    rmqamqp::ChannelMap map;
    EXPECT_THAT(map.assignId(), Eq(1));
    bsl::shared_ptr<rmqtestutil::MockSendChannel> channel =
        bsl::make_shared<rmqtestutil::MockSendChannel>();

    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(channel));

    EXPECT_CALL(*channel, open());

    map.openAll();
}

TEST(ChannelMap, HasChannelUnknownId)
{
    rmqamqp::ChannelMap map;

    EXPECT_FALSE(map.hasChannel(1));
}

TEST(ChannelMap, HasChannelReservedIdIsNotAssociated)
{
    rmqamqp::ChannelMap map;

    EXPECT_THAT(map.assignId(), Eq(1));

    // assignId reserves the id, but no channel has been associated yet
    EXPECT_FALSE(map.hasChannel(1));
}

TEST(ChannelMap, HasChannelAssociatedId)
{
    rmqamqp::ChannelMap map;
    EXPECT_THAT(map.assignId(), Eq(1));
    bsl::shared_ptr<rmqtestutil::MockSendChannel> channel =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(channel));

    EXPECT_TRUE(map.hasChannel(1));
    EXPECT_FALSE(map.hasChannel(2));
}

TEST(ChannelMap, HasChannelAfterRemove)
{
    rmqamqp::ChannelMap map;
    EXPECT_THAT(map.assignId(), Eq(1));
    bsl::shared_ptr<rmqtestutil::MockSendChannel> channel =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(channel));

    map.removeChannel(1);

    EXPECT_FALSE(map.hasChannel(1));
}

TEST(ChannelMap, HasChannelAgreesWithProcessReceived)
{
    rmqamqp::ChannelMap map;
    rmqamqp::Message msg;

    // Unknown, reserved and removed ids must all be rejected by both
    EXPECT_FALSE(map.hasChannel(1));
    EXPECT_FALSE(map.processReceived(1, msg));

    EXPECT_THAT(map.assignId(), Eq(1));
    EXPECT_FALSE(map.hasChannel(1));
    EXPECT_FALSE(map.processReceived(1, msg));

    bsl::shared_ptr<rmqtestutil::MockSendChannel> channel =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(channel));

    EXPECT_CALL(*channel, processReceived(_));

    EXPECT_TRUE(map.hasChannel(1));
    EXPECT_TRUE(map.processReceived(1, msg));
}

TEST(ChannelMap, ProcessReceivedWithChannel)
{
    rmqamqp::ChannelMap map;
    EXPECT_THAT(map.assignId(), Eq(1));
    bsl::shared_ptr<rmqtestutil::MockSendChannel> channel =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(channel));

    EXPECT_CALL(*channel, processReceived(_));

    rmqamqp::Message msg;
    EXPECT_TRUE(map.processReceived(1, msg));
}

TEST(ChannelMap, ProcessReceivedWithStaleChannel)
{
    rmqamqp::ChannelMap map;

    rmqamqp::Message msg;
    EXPECT_FALSE(map.processReceived(1, msg));
}

TEST(ChannelMap, ProcessReceivedToleratesRemoval)
{
    rmqamqp::ChannelMap map;
    EXPECT_THAT(map.assignId(), Eq(1));
    bsl::shared_ptr<rmqtestutil::MockSendChannel> channel =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(channel));

    EXPECT_CALL(*channel, processReceived(_))
        .WillOnce(RemoveFromMap(&map, 1, channel.get()));

    rmqamqp::Message msg;
    EXPECT_TRUE(map.processReceived(1, msg));
    EXPECT_THAT(map.getSendChannels(), IsEmpty());
}

TEST(ChannelMap, RemoveChannel)
{
    rmqamqp::ChannelMap map;
    EXPECT_THAT(map.assignId(), Eq(1));
    bsl::shared_ptr<rmqtestutil::MockSendChannel> channel =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(channel));

    EXPECT_THAT(channel.use_count(), Gt(1));

    map.removeChannel(1);

    EXPECT_THAT(channel.use_count(), Eq(1));
}

TEST(ChannelMap, RemoveStaleChannelDoesNothing)
{
    rmqamqp::ChannelMap map;

    map.removeChannel(1);
}

TEST(ChannelMap, RemoveChannelIfAssociated)
{
    rmqamqp::ChannelMap map;
    EXPECT_THAT(map.assignId(), Eq(1));
    bsl::shared_ptr<rmqtestutil::MockSendChannel> channel =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(channel));

    map.removeChannelIfAssociated(1, *channel);

    EXPECT_THAT(map.getSendChannels(), IsEmpty());
    EXPECT_THAT(map.assignId(), Eq(1));
}

TEST(ChannelMap, RemoveChannelIfAssociatedKeepsReusedId)
{
    rmqamqp::ChannelMap map;
    EXPECT_THAT(map.assignId(), Eq(1));
    bsl::shared_ptr<rmqtestutil::MockSendChannel> current =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    bsl::shared_ptr<rmqtestutil::MockSendChannel> previous =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(current));

    map.removeChannelIfAssociated(1, *previous);

    rmqamqp::ChannelMap::SendChannelMap expected;
    expected[1] = current;
    EXPECT_THAT(map.getSendChannels(), Eq(expected));
}

TEST(ChannelMap, GetSendChannels)
{
    rmqamqp::ChannelMap map;
    bsl::shared_ptr<rmqtestutil::MockSendChannel> channel =
        bsl::make_shared<rmqtestutil::MockSendChannel>();
    rmqamqp::ChannelMap::SendChannelMap m;
    m[1] = channel;
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::SendChannel>(channel));
    EXPECT_EQ(map.getSendChannels(), m);
}

TEST(ChannelMap, GetReceiveChannels)
{
    rmqamqp::ChannelMap map;
    bsl::shared_ptr<rmqtestutil::MockReceiveChannel> channel =
        bsl::make_shared<rmqtestutil::MockReceiveChannel>(
            bsl::make_shared<rmqt::ConsumerAckQueue>());
    rmqamqp::ChannelMap::ReceiveChannelMap m;
    m[1] = channel;
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::ReceiveChannel>(channel));
    EXPECT_EQ(map.getReceiveChannels(), m);
}

TEST(ChannelMap, PauseReceiveChannels)
{
    rmqamqp::ChannelMap map;

    rmqt::ConsumerConfig consumerConfig;
    consumerConfig.setConsumeOnlyFromHealthyHost(false);

    rmqt::ConsumerConfig consumerConfigHostHealthAware;

    bsl::shared_ptr<rmqtestutil::MockReceiveChannel> channel =
        bsl::make_shared<rmqtestutil::MockReceiveChannel>(
            bsl::make_shared<rmqt::ConsumerAckQueue>(),
            bsl::make_shared<rmqtestutil::MockRetryHandler>(),
            bsl::make_shared<rmqtestutil::MockTimerFactory>(),
            consumerConfig);

    bsl::shared_ptr<rmqtestutil::MockReceiveChannel> channelHostHealthAware =
        bsl::make_shared<rmqtestutil::MockReceiveChannel>(
            bsl::make_shared<rmqt::ConsumerAckQueue>(),
            bsl::make_shared<rmqtestutil::MockRetryHandler>(),
            bsl::make_shared<rmqtestutil::MockTimerFactory>(),
            consumerConfigHostHealthAware);

    rmqamqp::ChannelMap::ReceiveChannelMap m;
    m[1] = channel;
    m[2] = channelHostHealthAware;
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::ReceiveChannel>(channel));
    map.associateChannel(
        2, bsl::shared_ptr<rmqamqp::ReceiveChannel>(channelHostHealthAware));

    EXPECT_CALL(*channel, pause()).Times(0);
    EXPECT_CALL(*channelHostHealthAware, pause())
        .WillOnce(Return(rmqt::Future<>(rmqt::Result<>())));

    bool respectHostHealth = true;
    map.pauseReceiveChannels(respectHostHealth);

    EXPECT_CALL(*channel, pause())
        .WillOnce(Return(rmqt::Future<>(rmqt::Result<>())));
    EXPECT_CALL(*channelHostHealthAware, pause())
        .WillOnce(Return(rmqt::Future<>(rmqt::Result<>())));

    respectHostHealth = false;
    map.pauseReceiveChannels(respectHostHealth);
}

TEST(ChannelMap, ResumeReceiveChannels)
{
    rmqamqp::ChannelMap map;

    rmqt::ConsumerConfig consumerConfig;
    consumerConfig.setConsumeOnlyFromHealthyHost(false);

    rmqt::ConsumerConfig consumerConfigHostHealthAware;

    bsl::shared_ptr<rmqtestutil::MockReceiveChannel> channel =
        bsl::make_shared<rmqtestutil::MockReceiveChannel>(
            bsl::make_shared<rmqt::ConsumerAckQueue>(),
            bsl::make_shared<rmqtestutil::MockRetryHandler>(),
            bsl::make_shared<rmqtestutil::MockTimerFactory>(),
            consumerConfig);

    bsl::shared_ptr<rmqtestutil::MockReceiveChannel> channelHostHealthAware =
        bsl::make_shared<rmqtestutil::MockReceiveChannel>(
            bsl::make_shared<rmqt::ConsumerAckQueue>(),
            bsl::make_shared<rmqtestutil::MockRetryHandler>(),
            bsl::make_shared<rmqtestutil::MockTimerFactory>(),
            consumerConfigHostHealthAware);

    rmqamqp::ChannelMap::ReceiveChannelMap m;
    m[1] = channel;
    m[2] = channelHostHealthAware;
    map.associateChannel(1, bsl::shared_ptr<rmqamqp::ReceiveChannel>(channel));
    map.associateChannel(
        2, bsl::shared_ptr<rmqamqp::ReceiveChannel>(channelHostHealthAware));

    EXPECT_CALL(*channel, resume()).Times(0);
    EXPECT_CALL(*channelHostHealthAware, resume())
        .WillOnce(Return(rmqt::Future<>(rmqt::Result<>())));

    bool respectHostHealth = true;
    map.resumeReceiveChannels(respectHostHealth);

    EXPECT_CALL(*channel, resume())
        .WillOnce(Return(rmqt::Future<>(rmqt::Result<>())));
    EXPECT_CALL(*channelHostHealthAware, resume())
        .WillOnce(Return(rmqt::Future<>(rmqt::Result<>())));

    respectHostHealth = false;
    map.resumeReceiveChannels(respectHostHealth);
}
