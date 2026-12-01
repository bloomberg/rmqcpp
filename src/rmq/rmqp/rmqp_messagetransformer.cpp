// Copyright 2025 Bloomberg Finance L.P.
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

#include <rmqp_messagetransformer.h>

#include <bdlb_chartype.h>

#include <bsl_set.h>

namespace BloombergLP {
namespace rmqp {

const char TransformHeader::k_ORDER[]         = "sdk.transform";
const char TransformHeader::k_MARKER_PREFIX[] = "sdk.transform.";
const char TransformHeader::k_SEPARATOR       = ',';

bsl::string TransformHeader::markerHeader(const bsl::string& name)
{
    return k_MARKER_PREFIX + name;
}

rmqt::Result<>
TransformHeader::validateNames(const bsl::vector<bsl::string>& names)
{
    // Marker header names are AMQP short strings, at most 255 bytes
    const size_t maxLength = 255 - (sizeof(k_MARKER_PREFIX) - 1);

    bsl::set<bsl::string> seen;
    for (bsl::vector<bsl::string>::const_iterator it = names.begin();
         it != names.end();
         ++it) {
        if (it->empty()) {
            return rmqt::Result<>("Transformation name must not be empty");
        }
        if (it->size() > maxLength) {
            return rmqt::Result<>("Transformation name '" + *it +
                                  "' is longer than " +
                                  bsl::to_string(maxLength) + " characters");
        }
        for (bsl::string::const_iterator c = it->begin(); c != it->end(); ++c) {
            if (!bdlb::CharType::isAlnum(*c) && *c != '_' && *c != '-') {
                return rmqt::Result<>(
                    "Transformation name '" + *it +
                    "' may only contain letters, digits, '_' and '-'");
            }
        }
        if (!seen.insert(*it).second) {
            return rmqt::Result<>("Transformation '" + *it +
                                  "' is listed more than once");
        }
    }
    return rmqt::Result<>();
}

} // namespace rmqp
} // namespace BloombergLP
