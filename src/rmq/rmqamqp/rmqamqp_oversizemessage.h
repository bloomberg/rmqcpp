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

#ifndef INCLUDED_RMQAMQP_OVERSIZEMESSAGE
#define INCLUDED_RMQAMQP_OVERSIZEMESSAGE

#include <rmqt_properties.h>

#include <bdlb_guid.h>

#include <bsl_cstdint.h>
#include <bsl_optional.h>
#include <bsl_ostream.h>

namespace BloombergLP {
namespace rmqamqp {

class OversizeMessage {
  public:
    enum Reason { BODY_TOO_LARGE, HEADERS_TOO_DEEP };

    OversizeMessage(Reason reason,
                    bsl::uint64_t bodySize,
                    const rmqt::Properties& properties,
                    const bsl::optional<bdlb::Guid>& guid);

    Reason reason() const { return d_reason; }
    bsl::uint64_t bodySize() const { return d_bodySize; }
    const rmqt::Properties& properties() const { return d_properties; }
    const bsl::optional<bdlb::Guid>& guid() const { return d_guid; }

  private:
    Reason d_reason;
    bsl::uint64_t d_bodySize;
    rmqt::Properties d_properties;
    bsl::optional<bdlb::Guid> d_guid;
}; // class OversizeMessage

bsl::ostream& operator<<(bsl::ostream& os, OversizeMessage::Reason reason);

bsl::ostream& operator<<(bsl::ostream& os, const OversizeMessage& message);

} // namespace rmqamqp
} // namespace BloombergLP

#endif // ! INCLUDED_RMQAMQP_OVERSIZEMESSAGE
