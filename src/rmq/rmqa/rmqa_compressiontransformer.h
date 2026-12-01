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

#ifndef INCLUDED_RMQA_COMPRESSIONTRANSFORMER
#define INCLUDED_RMQA_COMPRESSIONTRANSFORMER

#include <rmqp_messagetransformer.h>
#include <rmqt_properties.h>
#include <rmqt_result.h>

#include <bsl_cstddef.h>
#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_vector.h>
#include <bslma_managedptr.h>
#include <bsls_keyword.h>

namespace BloombergLP {
namespace rmqa {

/// \class CompressionTransformer
/// \brief A message transformer that compresses messages using zstd
///
/// CompressionTransformers are typically bound to Producers and
/// Consumers, to process messages before sending and after receiving them.
///
/// Rolling out compression:
/// - Register a CompressionTransformer on every consumer of a queue before
///   any producer to it compresses. A consumer with no transformers delivers
///   compressed messages as received, still compressed. A consumer with other
///   transformers delivers them as received, flagged with
///   `rmqt::TransformState::ERROR_TRANSFORM_UNREGISTERED`.
/// - Give consumers a `maxDecompressedSize` at least as large as the
///   producers', or they will refuse compressed messages above their limit.
/// - To stop compressing, remove the transformer from the producers first.
///   Keep it on the consumers until every queue they read, including any
///   dead letter queues, holds no compressed messages.
///
/// Consumers using an older version of this library also undo compression,
/// if they have a CompressionTransformer registered.
class CompressionTransformer {
  public:
    /// Default limit on the size of a decompressed message: 128MiB
    static const bsl::size_t k_DEFAULT_MAX_DECOMPRESSED_SIZE =
        128 * 1024 * 1024;

    /// Messages smaller than this, 8KiB, are not compressed
    static const bsl::size_t k_MIN_COMPRESSED_SIZE = 8 * 1024;

    // CREATORS
    /// Create an instance of a CompressionTransformer. It may be used from
    /// multiple threads at once. Messages whose size header declares more
    /// than `maxDecompressedSize` bytes are not decompressed, so a malformed
    /// or malicious message can not make the consumer allocate more. Messages
    /// larger than `maxDecompressedSize` are not compressed either, so that a
    /// consumer with the same limit can read them.
    ///
    /// Each compression or decompression running at once uses its own zstd
    /// context, taken from a pool. The pool has no maximum size: it grows to
    /// the largest number of compressions or decompressions which have run at
    /// once, e.g. the number of threads sending through a producer plus the
    /// size of the consumers' thread pools, and keeps those contexts until
    /// the transformer is destroyed.
    ///
    /// Return an error if `maxDecompressedSize` is less than
    /// `k_MIN_COMPRESSED_SIZE`, as no message would be compressed.
    static rmqt::Result<rmqp::MessageTransformer>
    create(bsl::size_t maxDecompressedSize = k_DEFAULT_MAX_DECOMPRESSED_SIZE);

    explicit CompressionTransformer(
        bslma::ManagedPtr<rmqp::MessageTransformer>& impl);

    ~CompressionTransformer();

    // MANIPULATORS
    /// Transform the given `data` and `props` in-place into compressed form,
    /// if possible. Data is only compressed if it is at least
    /// `k_MIN_COMPRESSED_SIZE`, at most the limit given to `create`, and
    /// compression makes it smaller. The properties are updated to indicate
    /// that the message has been compressed.
    ///
    /// \param data  The data to be compressed
    /// \param props The message properties
    ///
    /// \return true   Returned if the data was successfully compressed
    /// \return false  Returned if the data is too small, exceeds the limit
    ///                given to `create`, does not compress, or no compression
    ///                context could be allocated. In this case, the data and
    ///                properties will remain unchanged
    /// \return error  Returned if the compression failed for any other
    ///                reason. The data and properties will remain
    ///                unchanged
    rmqt::Result<bool> transform(bsl::shared_ptr<bsl::vector<uint8_t> >& data,
                                 rmqt::Properties& props);

    /// Decompress the given `data` in-place and remove the compression
    /// headers from `props`. Only valid for data compressed by `transform`.
    ///
    /// \param data  The data to be decompressed
    /// \param props The message properties
    ///
    /// \return success  Returned if the data was successfully decompressed
    /// \return error    Returned if the compression headers are missing or
    ///                  invalid, the size exceeds the limit given to
    ///                  `create`, or decompression failed. In this case, the
    ///                  data and properties will remain unchanged
    rmqt::Result<>
    inverseTransform(bsl::shared_ptr<bsl::vector<uint8_t> >& data,
                     rmqt::Properties& props);

    /// Returns the header name used by this transformer to indicate
    /// that the message has been compressed.
    bsl::string name() const;

  private:
    CompressionTransformer(const CompressionTransformer&) BSLS_KEYWORD_DELETED;
    CompressionTransformer&
    operator=(const CompressionTransformer&) BSLS_KEYWORD_DELETED;

  private:
    bslma::ManagedPtr<rmqp::MessageTransformer> d_impl;
};

} // namespace rmqa
} // namespace BloombergLP

#endif
