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

#ifndef INCLUDED_RMQA_COMPRESSIONTRANSFORMERIMPL
#define INCLUDED_RMQA_COMPRESSIONTRANSFORMERIMPL

#include <rmqp_messagetransformer.h>
#include <rmqt_properties.h>
#include <rmqt_result.h>

#include <bdlcc_objectpool.h>

#include <bsl_cstddef.h>
#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_vector.h>
#include <bsls_keyword.h>

struct ZSTD_CCtx_s;
struct ZSTD_DCtx_s;

namespace BloombergLP {
namespace rmqa {

/// A zstd compression context, created on first use
class CompressionContext {
  public:
    CompressionContext();

    ~CompressionContext();

    /// Return the context, creating it if needed, or NULL if it could not be
    /// allocated
    ZSTD_CCtx_s* get();

  private:
    CompressionContext(const CompressionContext&) BSLS_KEYWORD_DELETED;
    CompressionContext&
    operator=(const CompressionContext&) BSLS_KEYWORD_DELETED;

    ZSTD_CCtx_s* d_context;
};

/// A zstd decompression context, created on first use
class DecompressionContext {
  public:
    DecompressionContext();

    ~DecompressionContext();

    /// Return the context, creating it if needed, or NULL if it could not be
    /// allocated
    ZSTD_DCtx_s* get();

  private:
    DecompressionContext(const DecompressionContext&) BSLS_KEYWORD_DELETED;
    DecompressionContext&
    operator=(const DecompressionContext&) BSLS_KEYWORD_DELETED;

    ZSTD_DCtx_s* d_context;
};

/// Compresses with zstd. Safe to use from multiple threads at once: each
/// compression or decompression takes a context from a pool, which grows to
/// the number of compressions or decompressions running at once.
class CompressionTransformerImpl : public rmqp::MessageTransformer {
  public:
    /// Create a transformer which neither compresses nor decompresses
    /// messages larger than `maxDecompressedSize` bytes
    explicit CompressionTransformerImpl(bsl::size_t maxDecompressedSize);

    ~CompressionTransformerImpl() BSLS_KEYWORD_OVERRIDE;

    rmqt::Result<bool> transform(bsl::shared_ptr<bsl::vector<uint8_t> >& data,
                                 rmqt::Properties& props) BSLS_KEYWORD_OVERRIDE;

    rmqt::Result<>
    inverseTransform(bsl::shared_ptr<bsl::vector<uint8_t> >& data,
                     rmqt::Properties& props) BSLS_KEYWORD_OVERRIDE;

    bsl::string name() const BSLS_KEYWORD_OVERRIDE
    {
        return bsl::string("compression");
    }

  private:
    rmqt::Result<> decompressZstd(bsl::shared_ptr<bsl::vector<uint8_t> >& data,
                                  size_t originalSize);

    CompressionTransformerImpl(const CompressionTransformerImpl&)
        BSLS_KEYWORD_DELETED;
    CompressionTransformerImpl&
    operator=(const CompressionTransformerImpl&) BSLS_KEYWORD_DELETED;

    const bsl::size_t d_maxDecompressedSize;
    bdlcc::ObjectPool<CompressionContext> d_compressionContexts;
    bdlcc::ObjectPool<DecompressionContext> d_decompressionContexts;
};

} // namespace rmqa
} // namespace BloombergLP

#endif
