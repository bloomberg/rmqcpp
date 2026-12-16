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

#include <rmqamqp_contentmaker.h>

#include <rmqt_fieldvalue.h>
#include <rmqt_message.h>
#include <rmqt_messageinternal.h>

#include <bdlb_guid.h>
#include <bdlb_guidutil.h>

#include <bsl_iostream.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

using namespace BloombergLP;
using namespace ::testing;

namespace {
rmqamqpt::BasicProperties propertiesWithGuidHeader(const bdlb::Guid& guid)
{
    rmqt::Properties properties;
    rmqt::MessageInternal::stampGuid(&properties, guid);

    return rmqamqpt::BasicProperties(properties);
}
} // namespace

TEST(ContentMaker, HeaderOnlyDoneTrue)
{
    rmqamqp::ContentMaker maker(rmqamqpt::ContentHeader(
        rmqamqpt::Constants::BASIC, 0, rmqamqpt::BasicProperties()));

    EXPECT_THAT(maker.done(), Eq(true));
    rmqt::Message msg(maker.message());
    EXPECT_FALSE(msg.payload());
    EXPECT_THAT(msg.payloadSize(), Eq(0));
}

TEST(ContentMaker, DoesNotInheritThePublishersGuid)
{
    const bdlb::Guid published = bdlb::GuidUtil::generate();

    rmqamqp::ContentMaker maker(rmqamqpt::ContentHeader(
        rmqamqpt::Constants::BASIC, 0, propertiesWithGuidHeader(published)));

    const rmqt::Message msg = maker.message();

    EXPECT_THAT(rmqt::MessageInternal::guid(msg), Ne(published));

    // Left on the message, so SendChannel can still correlate a return by it
    EXPECT_THAT(rmqt::MessageInternal::guidFromHeader(msg.properties()),
                Eq(bsl::optional<bdlb::Guid>(published)));
}

TEST(ContentMaker, TwoDeliveriesOfOneMessageGetDifferentGuids)
{
    const rmqamqpt::BasicProperties published =
        propertiesWithGuidHeader(bdlb::GuidUtil::generate());

    rmqamqp::ContentMaker first(
        rmqamqpt::ContentHeader(rmqamqpt::Constants::BASIC, 0, published));
    rmqamqp::ContentMaker second(
        rmqamqpt::ContentHeader(rmqamqpt::Constants::BASIC, 0, published));

    EXPECT_THAT(rmqt::MessageInternal::guid(first.message()),
                Ne(rmqt::MessageInternal::guid(second.message())));
}

TEST(ContentMaker, GeneratesAGuidWhenTheHeaderIsAbsent)
{
    rmqamqp::ContentMaker maker(rmqamqpt::ContentHeader(
        rmqamqpt::Constants::BASIC, 0, rmqamqpt::BasicProperties()));

    const rmqt::Message msg = maker.message();

    EXPECT_THAT(rmqt::MessageInternal::guid(msg), Ne(bdlb::Guid()));
    EXPECT_FALSE(msg.headers());
}
