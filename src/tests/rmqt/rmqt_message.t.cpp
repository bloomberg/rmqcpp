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

#include <rmqt_message.h>
#include <rmqt_messageinternal.h>

#include <rmqt_fieldvalue.h>
#include <rmqt_properties.h>

#include <bdlb_guidutil.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <bsl_memory.h>
#include <bsl_optional.h>
#include <bsl_sstream.h>
#include <bsl_string.h>
#include <bsl_vector.h>

using namespace BloombergLP;
using namespace ::testing;

namespace {
bsl::shared_ptr<bsl::vector<uint8_t> > payload(const bsl::string& data)
{
    return bsl::make_shared<bsl::vector<uint8_t> >(data.begin(), data.end());
}

bsl::optional<bsl::string> guidHeader(const rmqt::Message& msg)
{
    if (!msg.properties().headers) {
        return bsl::nullopt;
    }
    const rmqt::FieldTable::const_iterator it =
        msg.properties().headers->find(rmqt::MessageInternal::k_GUID_HEADER);
    if (it == msg.properties().headers->end() ||
        !it->second.is<bsl::string>()) {
        return bsl::nullopt;
    }
    return it->second.the<bsl::string>();
}

} // namespace

TEST(MessageTests, Breathing)
{
    rmqt::Message msg;
    EXPECT_FALSE(msg.headers());
    EXPECT_TRUE(msg.messageId().empty());
    EXPECT_FALSE(msg.payload());
    EXPECT_EQ(msg.payloadSize(), 0);
    msg.properties();
    EXPECT_TRUE(msg.isPersistent());
}

TEST(MessageTests, BasicMessage)
{
    bsl::string foo = "foo";
    rmqt::Message msg(
        bsl::make_shared<bsl::vector<uint8_t> >(foo.begin(), foo.end()));
    EXPECT_FALSE(msg.messageId().empty());
    EXPECT_THAT(msg.payloadSize(), Eq(foo.size()));
}

TEST(MessageTests, FromProperties)
{
    bsl::string foo = "foo";
    rmqt::Properties props;
    props.contentType     = "text/plain; charset=us-ascii";
    props.contentEncoding = "7bit";
    rmqt::Message msg(
        bsl::make_shared<bsl::vector<uint8_t> >(foo.begin(), foo.end()), props);
    EXPECT_FALSE(msg.messageId().empty());
    EXPECT_THAT(msg.payloadSize(), Eq(foo.size()));
    EXPECT_THAT(msg.isPersistent(), Eq(false));
    EXPECT_THAT(msg.properties().contentEncoding.value(), Eq("7bit"));
    EXPECT_THAT(msg.properties().contentType.value(),
                Eq("text/plain; charset=us-ascii"));
}

TEST(MessageTests, MessageIdIsReadableWhenTheCallerUnsetsIt)
{
    rmqt::Message msg(payload("foo"));
    msg.properties().messageId.reset();

    EXPECT_THAT(msg.messageId(), Eq(""));
}

TEST(MessageGuidTests, GuidIsNotWrittenIntoTheCallersProperties)
{
    // The header is a wire concern. `rmqt::MessageInternal::onWire` adds
    // it, when the publish frame is built.
    const rmqt::Message msg(payload("foo"));

    EXPECT_THAT(guidHeader(msg), Eq(bsl::nullopt));
    EXPECT_FALSE(msg.headers());
}

TEST(MessageGuidTests, MessageIdIsTheGuidWhenTheCallerSetsNone)
{
    const rmqt::Message msg(payload("foo"));

    EXPECT_THAT(
        msg.messageId(),
        Eq(bdlb::GuidUtil::guidToString(rmqt::MessageInternal::guid(msg))));
}

TEST(MessageGuidTests, CallerMessageIdIsCarriedUnaltered)
{
    const rmqt::Message msg(payload("foo"), "position-1.100.200");

    EXPECT_THAT(msg.messageId(), Eq("position-1.100.200"));
}

TEST(MessageGuidTests, RepeatedMessageIdGetsItsOwnGuid)
{
    const rmqt::Message first(payload("foo"), "position-1.100.200");
    const rmqt::Message second(payload("foo"), "position-1.100.200");

    EXPECT_THAT(rmqt::MessageInternal::guid(first),
                Ne(rmqt::MessageInternal::guid(second)));
}

TEST(MessageGuidTests, GuidShapedMessageIdIsNotAdopted)
{
    const bsl::string messageId =
        bdlb::GuidUtil::guidToString(bdlb::GuidUtil::generate());

    const rmqt::Message first(payload("foo"), messageId);
    const rmqt::Message second(payload("foo"), messageId);

    bdlb::Guid parsed;
    ASSERT_EQ(0, bdlb::GuidUtil::guidFromString(&parsed, messageId));

    EXPECT_THAT(rmqt::MessageInternal::guid(first), Ne(parsed));
    EXPECT_THAT(rmqt::MessageInternal::guid(first),
                Ne(rmqt::MessageInternal::guid(second)));
}

TEST(MessageGuidTests, TheWireCarriesAMessageIdWhenTheCallerClearsIt)
{
    // The constructors default an empty id to the guid, but `properties()`
    // is public, so the rule has to hold on the wire too
    rmqt::Message msg(payload("foo"));
    msg.properties().messageId = "";

    EXPECT_THAT(
        rmqt::MessageInternal::wireProperties(msg).messageId.value(),
        Eq(bdlb::GuidUtil::guidToString(rmqt::MessageInternal::guid(msg))));
    EXPECT_THAT(
        rmqt::MessageInternal::onWire(msg).messageId(),
        Eq(bdlb::GuidUtil::guidToString(rmqt::MessageInternal::guid(msg))));
    EXPECT_THAT(msg.messageId(), Eq(""));
}

TEST(MessageGuidTests, GuidIsRecoverableFromWireProperties)
{
    const rmqt::Message sent(payload("foo"), "not-a-guid");

    const bsl::optional<bdlb::Guid> recovered =
        rmqt::MessageInternal::guidFromHeader(
            rmqt::MessageInternal::wireProperties(sent));

    ASSERT_TRUE(recovered);
    EXPECT_THAT(*recovered, Eq(rmqt::MessageInternal::guid(sent)));
}

TEST(MessageGuidTests, GuidIsRecoverableWhenTheMessageIdIsTruncated)
{
    const bsl::string longId(300, 'x');

    const rmqt::Message sent(payload("foo"), longId);
    rmqt::Properties wire = rmqt::MessageInternal::wireProperties(sent);
    wire.messageId        = longId.substr(0, 255);

    const bsl::optional<bdlb::Guid> recovered =
        rmqt::MessageInternal::guidFromHeader(wire);

    ASSERT_TRUE(recovered);
    EXPECT_THAT(*recovered, Eq(rmqt::MessageInternal::guid(sent)));
}

TEST(MessageGuidTests, CallerHeaderTableIsNotModified)
{
    bsl::shared_ptr<rmqt::FieldTable> headers =
        bsl::make_shared<rmqt::FieldTable>();
    (*headers)["application-header"] = bsl::string("value");

    const rmqt::Message msg(payload("foo"), "", headers);

    EXPECT_THAT(*headers,
                Not(Contains(Key(rmqt::MessageInternal::k_GUID_HEADER))));
    EXPECT_THAT(guidHeader(msg), Eq(bsl::nullopt));
    EXPECT_THAT(msg.properties().headers->find("application-header"),
                Ne(msg.properties().headers->end()));
    EXPECT_THAT(msg.headers()->size(), Eq(1u));
}

TEST(MessageGuidTests, RecoveredGuidStillLeavesAMessageIdToRead)
{
    rmqt::Properties props;
    props.headers              = bsl::make_shared<rmqt::FieldTable>();
    const bdlb::Guid published = bdlb::GuidUtil::generate();
    (*props.headers)[rmqt::MessageInternal::k_GUID_HEADER] =
        bsl::string(bdlb::GuidUtil::guidToString(published));

    const rmqt::Message msg =
        rmqt::MessageInternal::rebuild(payload("foo"), props, published);

    EXPECT_THAT(rmqt::MessageInternal::guid(msg), Eq(published));
    EXPECT_THAT(msg.messageId(), Eq(bdlb::GuidUtil::guidToString(published)));
}

TEST(MessageGuidTests, UnparseableGuidHeaderIsNotRecoveredAndIsLeftAlone)
{
    rmqt::Properties props;
    props.headers = bsl::make_shared<rmqt::FieldTable>();
    (*props.headers)[rmqt::MessageInternal::k_GUID_HEADER] =
        bsl::string("nonsense");

    EXPECT_THAT(rmqt::MessageInternal::guidFromHeader(props), Eq(bsl::nullopt));

    const rmqt::Message msg = rmqt::MessageInternal::rebuild(
        payload("foo"), props, bdlb::GuidUtil::generate());

    EXPECT_THAT(guidHeader(msg), Eq("nonsense"));
}

TEST(MessageGuidTests, RebuildUsesTheGuidItIsGiven)
{
    rmqt::Properties props;
    props.messageId = "theirs";

    const bdlb::Guid given = bdlb::GuidUtil::generate();
    const rmqt::Message msg =
        rmqt::MessageInternal::rebuild(payload("foo"), props, given);

    EXPECT_THAT(rmqt::MessageInternal::guid(msg), Eq(given));
    EXPECT_THAT(msg.messageId(), Eq("theirs"));
}

TEST(MessageGuidTests, RebuildLeavesTheConsumedPropertiesAlone)
{
    rmqt::Properties props;
    props.headers              = bsl::make_shared<rmqt::FieldTable>();
    (*props.headers)["theirs"] = bsl::string("value");

    const rmqt::Message msg = rmqt::MessageInternal::rebuild(
        payload("foo"), props, bdlb::GuidUtil::generate());

    EXPECT_THAT(guidHeader(msg), Eq(bsl::nullopt));
    EXPECT_THAT(msg.headers()->size(), Eq(1));
}

TEST(MessageGuidTests, RebuildAddsNoHeaderTableToAMessageWithoutOne)
{
    const rmqt::Message msg = rmqt::MessageInternal::rebuild(
        payload("foo"), rmqt::Properties(), bdlb::GuidUtil::generate());

    EXPECT_FALSE(msg.headers());
}

TEST(MessageGuidTests, DefaultMessagesDoNotShareAGuid)
{
    const rmqt::Message one;
    const rmqt::Message two;

    EXPECT_THAT(rmqt::MessageInternal::guid(one), Ne(bdlb::Guid()));
    EXPECT_THAT(rmqt::MessageInternal::guid(one),
                Ne(rmqt::MessageInternal::guid(two)));
    EXPECT_FALSE(one.headers());
    EXPECT_TRUE(one.messageId().empty());
}

TEST(MessageGuidTests, ConstructingFromConsumedPropertiesDoesNotInheritTheGuid)
{
    const rmqt::Message upstream(payload("foo"), "upstream-id");

    const rmqt::Message forwarded(payload("foo"), upstream.properties());

    EXPECT_THAT(rmqt::MessageInternal::guid(forwarded),
                Ne(rmqt::MessageInternal::guid(upstream)));
    EXPECT_THAT(forwarded.messageId(), Eq("upstream-id"));
}

TEST(MessageGuidTests, TwoForwardedCopiesDoNotCollide)
{
    const rmqt::Message upstream(payload("foo"), "upstream-id");

    const rmqt::Message first(payload("foo"), upstream.properties());
    const rmqt::Message second(payload("foo"), upstream.properties());

    EXPECT_THAT(rmqt::MessageInternal::guid(first),
                Ne(rmqt::MessageInternal::guid(second)));
}

TEST(MessageGuidTests, StampGuidRestoresTheHeaderOverAReplacedTable)
{
    const rmqt::Message msg(payload("foo"));

    rmqt::Properties props     = msg.properties();
    props.headers              = bsl::make_shared<rmqt::FieldTable>();
    (*props.headers)["theirs"] = bsl::string("kept");

    rmqt::MessageInternal::stampGuid(&props, rmqt::MessageInternal::guid(msg));

    EXPECT_THAT(
        (*props.headers)[rmqt::MessageInternal::k_GUID_HEADER]
            .the<bsl::string>(),
        Eq(bdlb::GuidUtil::guidToString(rmqt::MessageInternal::guid(msg))));
    EXPECT_THAT((*props.headers)["theirs"].the<bsl::string>(), Eq("kept"));
}

TEST(MessageTests, UpdateProperties)
{
    bsl::string foo = "foo";
    rmqt::Message msg(
        bsl::make_shared<bsl::vector<uint8_t> >(foo.begin(), foo.end()));
    EXPECT_FALSE(msg.messageId().empty());
    EXPECT_THAT(msg.payloadSize(), Eq(foo.size()));
    EXPECT_THAT(msg.isPersistent(), Eq(true));
    msg.updateDeliveryMode(rmqt::DeliveryMode::NON_PERSISTENT);
    EXPECT_THAT(msg.isPersistent(), Eq(false));
    EXPECT_FALSE(msg.properties().priority);
    bsl::uint8_t priority_255(255), priority_1(1);
    msg.updateMessagePriority(priority_255);
    EXPECT_TRUE(msg.properties().priority);
    EXPECT_THAT(msg.properties().priority.value(), Eq(priority_255));
    msg.updateMessagePriority(priority_1);
    EXPECT_THAT(msg.properties().priority.value(), Eq(priority_1));
}
