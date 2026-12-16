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

#ifndef INCLUDED_RMQP_MESSAGETRANSFORMER
#define INCLUDED_RMQP_MESSAGETRANSFORMER

#include <rmqt_properties.h>
#include <rmqt_result.h>

#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_vector.h>

namespace BloombergLP {
namespace rmqp {

/// \brief The message headers used to describe applied transformations.
///
/// These names form part of the on-the-wire contract. A message which had any
/// transformation applied carries:
///
/// - one `markerHeader(name)` header per applied transformation, and
/// - a single `k_ORDER` header listing those names, separated by
///   `k_SEPARATOR`, in the order they were applied.
///
/// A consumer with transformers inverts the transformations in the reverse of
/// the listed order, and rejects marker headers without the `k_ORDER` header.
/// A consumer without transformers delivers messages as received.
///
/// Any header `markerHeader(name)` is treated as a marker, whatever its value.
/// A transformation's own headers, `sdk.transform.<name>.<header>`, are not
/// markers, as names can not contain '.'.
struct TransformHeader {
    /// Header listing the applied transformations in application order
    static const char k_ORDER[];

    /// Prefix of the per-transformation marker header
    static const char k_MARKER_PREFIX[];

    /// Separator between names in the `k_ORDER` header
    static const char k_SEPARATOR;

    /// Return the name of the marker header for the transformation `name`
    static bsl::string markerHeader(const bsl::string& name);

    /// Return an error unless the transformations `names` can be registered
    /// together. The following rules apply:
    /// - Each name must be 1 to 241 characters, so that its marker header
    ///   fits in an AMQP short string.
    /// - Each name may only contain ASCII letters, digits, `_` and `-`, so
    ///   that it can be listed in the `k_ORDER` header and its marker header
    ///   can not clash with another transformation's headers.
    /// - No name may be repeated.
    static rmqt::Result<> validateNames(const bsl::vector<bsl::string>& names);
};

/// \brief Abstract class for message transformations.
///
/// Thread safety: a transformer may be called from several threads at once.
/// A producer calls `transform` on each thread which sends, a consumer calls
/// `inverseTransform` on its thread pool, and one transformer may be shared
/// by several producers and consumers. Implementations must therefore be
/// safe to call concurrently, e.g. keep no per-message state in members, or
/// guard it. `name` must always return the same value.
///
/// A transformation may add its own headers, conventionally named
/// `sdk.transform.<name>.<header>`. It must not add or remove the `k_ORDER`
/// or marker headers, which the library manages. `sdk.guid` is also the
/// library's, and is rewritten before the message goes on the wire.
class MessageTransformer {
  public:
    virtual ~MessageTransformer() {};

    /// \brief Transform the data and properties of a message.
    ///
    /// The transform method can modify the data and properties of a message
    /// (ideally in place).
    /// It should return `true` if the transformation was successful and should
    /// be reversed upon receipt of this message, `false` if the transformation
    /// was not applicable or should not be reversed, and an error message if
    /// the transformation failed due to an error.
    virtual rmqt::Result<bool>
    transform(bsl::shared_ptr<bsl::vector<uint8_t> >& data,
              rmqt::Properties& props) = 0;

    /// \brief Inverse transform the data and properties of a message.
    ///
    /// This method should reverse the effects of the `transform` method.
    /// It should return an empty Result on success, or an error message
    /// on failure.
    virtual rmqt::Result<>
    inverseTransform(bsl::shared_ptr<bsl::vector<uint8_t> >& data,
                     rmqt::Properties& props) = 0;

    /// \brief Return the name of the transformation.
    ///
    /// The name is sent with each transformed message, so a consumer can find
    /// the transformer to undo it. It must pass
    /// `TransformHeader::validateNames`.
    virtual bsl::string name() const = 0;
};

} // namespace rmqp
} // namespace BloombergLP

#endif
