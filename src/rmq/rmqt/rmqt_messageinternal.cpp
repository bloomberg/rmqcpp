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

#include <rmqt_messageinternal.h>

#include <rmqt_fieldvalue.h>
#include <rmqt_properties.h>

#include <ball_log.h>
#include <bdlb_guidutil.h>
#include <bsls_assert.h>

#include <bsl_string.h>

namespace BloombergLP {
namespace rmqt {

namespace {
BALL_LOG_SET_NAMESPACE_CATEGORY("RMQT.MESSAGEINTERNAL")
}

const char MessageInternal::k_GUID_HEADER[] = "sdk.guid";

const bdlb::Guid& MessageInternal::guid(const Message& message)
{
    return message.d_guid;
}

void MessageInternal::stampGuid(rmqt::Properties* properties,
                                const bdlb::Guid& guid)
{
    BSLS_ASSERT(properties);

    if (!properties->headers) {
        properties->headers = bsl::make_shared<rmqt::FieldTable>();
    }

    (*properties->headers)[k_GUID_HEADER] =
        bsl::string(bdlb::GuidUtil::guidToString(guid));
}

bsl::optional<bdlb::Guid>
MessageInternal::guidFromHeader(const rmqt::Properties& properties)
{
    if (!properties.headers) {
        return bsl::nullopt;
    }

    const rmqt::FieldTable::const_iterator it =
        properties.headers->find(k_GUID_HEADER);
    if (it == properties.headers->end() || !it->second.is<bsl::string>()) {
        return bsl::nullopt;
    }

    bdlb::Guid guid;
    if (0 !=
        bdlb::GuidUtil::guidFromString(&guid, it->second.the<bsl::string>())) {
        BALL_LOG_WARN << "Ignoring unparseable " << k_GUID_HEADER
                      << " header: " << it->second.the<bsl::string>();
        return bsl::nullopt;
    }

    return guid;
}

Message MessageInternal::rebuild(
    const bsl::shared_ptr<const bsl::vector<uint8_t> >& rawData,
    const rmqt::Properties& properties,
    const bdlb::Guid& guid)
{
    return Message(rawData, properties, guid);
}

} // namespace rmqt
} // namespace BloombergLP
