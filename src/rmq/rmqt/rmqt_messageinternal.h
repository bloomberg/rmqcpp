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

#ifndef INCLUDED_RMQT_MESSAGEINTERNAL
#define INCLUDED_RMQT_MESSAGEINTERNAL

#include <rmqt_message.h>
#include <rmqt_properties.h>

#include <bdlb_guid.h>

#include <bsl_memory.h>
#include <bsl_optional.h>
#include <bsl_vector.h>

namespace BloombergLP {
namespace rmqt {

/// \brief Message internals shared between this library's packages
///
/// This header is not installed, so an application building against a
/// released library cannot include it. Nothing here is part of the library's
/// interface and all of it may change between releases.
struct MessageInternal {
    /// Header carrying the library's identifier. The `sdk.` prefix is
    /// reserved by this library.
    static const char k_GUID_HEADER[];

    /// The library's identifier for `message`
    static const bdlb::Guid& guid(const Message& message);

    /// Write `guid` into `properties`' `k_GUID_HEADER`
    ///
    /// Writes in place, so `properties` must own its header table. Copying
    /// `Properties` or `Message` gives the copy its own.
    static void stampGuid(Properties* properties, const bdlb::Guid& guid);

    /// The guid in `properties`' `k_GUID_HEADER`, unset if absent or
    /// unparseable
    static bsl::optional<bdlb::Guid>
    guidFromHeader(const Properties& properties);

    /// Write `guid` into `properties`' `messageId` if it has none
    ///
    /// Applied at construction so a message always has an id to read, and
    /// again on the wire, since `properties()` is public and the value may
    /// have been cleared since.
    static void defaultMessageIdToGuid(Properties* properties,
                                       const bdlb::Guid& guid);

    /// Rebuild a message with `guid` rather than a generated one
    ///
    /// For content read back off the wire, and for a message this library
    /// re-expresses in process while transforming it. Like the public
    /// constructors it defaults an empty `messageId` and stamps no header,
    /// so a consumed message reaches the application as the broker
    /// delivered it. `onWire` is what stamps, on the publish path.
    ///
    /// Callers rebuilding a message they already hold pass that message's
    /// guid. Callers rebuilding content off the wire generate one, so a
    /// delivery does not inherit the guid of whoever published it.
    static Message
    rebuild(const bsl::shared_ptr<const bsl::vector<uint8_t> >& rawData,
            const Properties& properties,
            const bdlb::Guid& guid);

    /// `message`'s properties as they go on the wire, carrying
    /// `k_GUID_HEADER`
    static Properties wireProperties(const Message& message);

    /// `message` as it goes on the wire
    ///
    /// A copy: `message` keeps the properties it was given.
    static Message onWire(const Message& message);
};

} // namespace rmqt
} // namespace BloombergLP

#endif
