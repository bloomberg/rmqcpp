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

#include <rmqt_fieldvalue.h>
#include <rmqt_messageinternal.h>
#include <rmqt_properties.h>

#include <bdlb_guidutil.h>

#include <bsl_string.h>

namespace BloombergLP {
namespace rmqt {

namespace {

rmqt::Properties
initialiseProperties(const bsl::string& msgId = "",
                     const bsl::shared_ptr<rmqt::FieldTable>& headers =
                         bsl::shared_ptr<rmqt::FieldTable>())
{
    rmqt::Properties p;
    p.headers      = headers ? bsl::make_shared<rmqt::FieldTable>(*headers)
                             : bsl::shared_ptr<rmqt::FieldTable>();
    p.messageId    = msgId;
    p.deliveryMode = rmqt::DeliveryMode::PERSISTENT;
    return p;
}

void defaultMessageIdToGuid(rmqt::Properties& p, const bdlb::Guid& guid)
{
    // messageId() reads the value unconditionally, so it cannot be left unset
    if (p.messageId.value_or("").empty()) {
        p.messageId = bdlb::GuidUtil::guidToString(guid);
    }
}

void recordGuid(rmqt::Properties& p, const bdlb::Guid& guid)
{
    rmqt::MessageInternal::stampGuid(&p, guid);
    defaultMessageIdToGuid(p, guid);
}

} // namespace

Message::Message()
: d_guid(bdlb::GuidUtil::generate())
, d_message()
, d_properties(initialiseProperties())
{
    // No payload to publish, so nothing is recorded in the properties. The
    // guid is still generated, so two of these do not collide in a store.
}

Message::Message(const bsl::shared_ptr<bsl::vector<uint8_t> >& rawData,
                 const bsl::string& messageId,
                 const bsl::shared_ptr<rmqt::FieldTable>& headers)
: d_guid(bdlb::GuidUtil::generate())
, d_message(rawData)
, d_properties(initialiseProperties(messageId, headers))
{
    recordGuid(d_properties, d_guid);
}

Message::Message(const bsl::shared_ptr<const bsl::vector<uint8_t> >& rawData,
                 const rmqt::Properties& properties)
: d_guid(bdlb::GuidUtil::generate())
, d_message(rawData)
, d_properties(properties)
{
    recordGuid(d_properties, d_guid);
}

Message::Message(const bsl::shared_ptr<bsl::vector<uint8_t> >& rawData,
                 const rmqt::Properties& properties)
: d_guid(bdlb::GuidUtil::generate())
, d_message(rawData)
, d_properties(properties)
{
    recordGuid(d_properties, d_guid);
}

Message::Message(const bsl::shared_ptr<const bsl::vector<uint8_t> >& rawData,
                 const rmqt::Properties& properties,
                 const bdlb::Guid& guid)
: d_guid(guid)
, d_message(rawData)
, d_properties(properties)
{
    defaultMessageIdToGuid(d_properties, d_guid);
}

bsl::ostream& operator<<(bsl::ostream& os, const rmqt::Message& message)
{
    os << "Message = [ "
       << "guid: " << MessageInternal::guid(message)
       << ", payloadSize: " << message.payloadSize()
       << ", messageId: " << message.properties().messageId
       << ", headers: OMITTED ]";
    return os;
}

bool operator==(const rmqt::Message& lhs, const rmqt::Message& rhs)
{
    return (&lhs == &rhs) ||
           (MessageInternal::guid(lhs) == MessageInternal::guid(rhs) &&
            lhs.properties() == rhs.properties());
}

bool operator!=(const rmqt::Message& lhs, const rmqt::Message& rhs)
{
    return !(lhs == rhs);
}

} // namespace rmqt
} // namespace BloombergLP
