// Copyright 2026 Bloomberg Finance L.P.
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

#include <rmqamqp_oversizemessage.h>

namespace BloombergLP {
namespace rmqamqp {

OversizeMessage::OversizeMessage(Reason reason,
                                 bsl::uint64_t bodySize,
                                 const rmqt::Properties& properties,
                                 const bsl::optional<bdlb::Guid>& guid)
: d_reason(reason)
, d_bodySize(bodySize)
, d_properties(properties)
, d_guid(guid)
{
}

bsl::ostream& operator<<(bsl::ostream& os, OversizeMessage::Reason reason)
{
    switch (reason) {
        case OversizeMessage::BODY_TOO_LARGE:
            return os << "BODY_TOO_LARGE";
        case OversizeMessage::HEADERS_TOO_DEEP:
            return os << "HEADERS_TOO_DEEP";
    }
    return os << "UNKNOWN(" << static_cast<int>(reason) << ")";
}

bsl::ostream& operator<<(bsl::ostream& os, const OversizeMessage& message)
{
    os << "OversizeMessage = [ reason: " << message.reason()
       << ", bodySize: " << message.bodySize()
       << ", messageId: " << message.properties().messageId << ", guid: ";
    if (message.guid()) {
        os << *message.guid();
    }
    else {
        os << "NONE";
    }
    return os << ", headers: OMITTED ]";
}

} // namespace rmqamqp
} // namespace BloombergLP
