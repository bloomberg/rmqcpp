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

#ifdef RMQCPP_ENABLE_COMPRESSION

#include <rmqa_compressiontransformerimpl.h>

#include <rmqa_compressiontransformer.h>
#include <rmqp_messagetransformer.h>
#include <rmqt_fieldvalue.h>
#include <rmqt_properties.h>
#include <rmqt_result.h>

#include <ball_log.h>

#include <zstd.h>
#include <zstd_errors.h>

#include <bsl_memory.h>
#include <bsl_new.h>
#include <bsl_string.h>
#include <bsl_vector.h>
#include <bsls_assert.h>
#include <bsls_keyword.h>

namespace BloombergLP {
namespace rmqa {

namespace {
BALL_LOG_SET_CLASS_CATEGORY("RMQA.COMPRESSIONTRANSFORMERIMPL");

/// Return the size header as a signed 64 bit value, or -1 if it is not an
/// integer. A producer may encode it in any integer width.
int64_t readCompressedSize(const rmqt::FieldValue& value)
{
    if (value.is<int64_t>()) {
        return value.the<int64_t>();
    }
    if (value.is<int32_t>()) {
        return value.the<int32_t>();
    }
    if (value.is<int16_t>()) {
        return value.the<int16_t>();
    }
    if (value.is<int8_t>()) {
        return value.the<int8_t>();
    }
    if (value.is<uint64_t>()) {
        // Values above INT64_MAX become negative and are rejected
        return static_cast<int64_t>(value.the<uint64_t>());
    }
    if (value.is<uint32_t>()) {
        return value.the<uint32_t>();
    }
    if (value.is<uint16_t>()) {
        return value.the<uint16_t>();
    }
    if (value.is<uint8_t>()) {
        return value.the<uint8_t>();
    }
    return -1;
}

/// Take a context from `pool` and return it when destroyed
template <class CONTEXT>
class PooledContext {
  public:
    explicit PooledContext(bdlcc::ObjectPool<CONTEXT>& pool)
    : d_pool(pool)
    , d_context(pool.getObject())
    {
    }

    ~PooledContext() { d_pool.releaseObject(d_context); }

    CONTEXT* operator->() { return d_context; }

  private:
    PooledContext(const PooledContext&) BSLS_KEYWORD_DELETED;
    PooledContext& operator=(const PooledContext&) BSLS_KEYWORD_DELETED;

    bdlcc::ObjectPool<CONTEXT>& d_pool;
    CONTEXT* d_context;
};
} // namespace

CompressionContext::CompressionContext()
: d_context(NULL)
{
}

CompressionContext::~CompressionContext() { ZSTD_freeCCtx(d_context); }

ZSTD_CCtx* CompressionContext::get()
{
    if (!d_context) {
        d_context = ZSTD_createCCtx();
    }
    return d_context;
}

DecompressionContext::DecompressionContext()
: d_context(NULL)
{
}

DecompressionContext::~DecompressionContext() { ZSTD_freeDCtx(d_context); }

ZSTD_DCtx* DecompressionContext::get()
{
    if (!d_context) {
        d_context = ZSTD_createDCtx();
    }
    return d_context;
}

CompressionTransformerImpl::CompressionTransformerImpl(
    bsl::size_t maxDecompressedSize)
: d_maxDecompressedSize(maxDecompressedSize)
, d_compressionContexts(1)
, d_decompressionContexts(1)
{
    BSLS_ASSERT(maxDecompressedSize >=
                CompressionTransformer::k_MIN_COMPRESSED_SIZE);
}

CompressionTransformerImpl::~CompressionTransformerImpl() {}

rmqt::Result<bool> CompressionTransformerImpl::transform(
    bsl::shared_ptr<bsl::vector<uint8_t> >& data,
    rmqt::Properties& props)
{
    if (data->size() < CompressionTransformer::k_MIN_COMPRESSED_SIZE) {
        // Do not compress small messages
        return rmqt::Result<bool>(bsl::make_shared<bool>(false));
    }

    if (data->size() > d_maxDecompressedSize) {
        // A consumer with the same limit would refuse to decompress it
        BALL_LOG_WARN << "Message of " << data->size()
                      << " bytes exceeds the decompression limit of "
                      << d_maxDecompressedSize
                      << " bytes. Message will not be compressed.";
        return rmqt::Result<bool>(bsl::make_shared<bool>(false));
    }

    PooledContext<CompressionContext> context(d_compressionContexts);
    if (!context->get()) {
        BALL_LOG_WARN << "Failed to allocate ZSTD context. Message will not "
                         "be compressed.";
        return rmqt::Result<bool>(bsl::make_shared<bool>(false));
    }

    // Allocate space for compressed data
    const bsl::shared_ptr<bsl::vector<uint8_t> > compressedData =
        bsl::make_shared<bsl::vector<uint8_t> >(
            ZSTD_compressBound(data->size()));

    // Perform the compression
    const size_t compressedSize = ZSTD_compressCCtx(context->get(),
                                                    compressedData->data(),
                                                    compressedData->size(),
                                                    data->data(),
                                                    data->size(),
                                                    1);

    if (ZSTD_isError(compressedSize)) {
        return rmqt::Result<bool>(
            ZSTD_getErrorName(ZSTD_getErrorCode(compressedSize)));
    }

    if (compressedSize >= data->size()) {
        // Not compressible, send as it is
        return rmqt::Result<bool>(bsl::make_shared<bool>(false));
    }

    // Update headers, replacing any already present so that they describe the
    // data sent
    if (!props.headers) {
        props.headers = bsl::make_shared<rmqt::FieldTable>();
    }
    (*props.headers)["sdk.transform.compression.alg"] =
        rmqt::FieldValue(bsl::string("zstd"));
    (*props.headers)["sdk.transform.compression.size"] =
        rmqt::FieldValue(static_cast<int64_t>(data->size()));

    // Destroy the old data and replace it with compressed data. The buffer was
    // sized for the worst case, larger than the input, and the producer keeps
    // the message until it is confirmed, so release the unused capacity
    data = compressedData;
    data->resize(compressedSize);
    data->shrink_to_fit();
    return rmqt::Result<bool>(bsl::make_shared<bool>(true));
}

// Decompression errors are returned to the caller, which logs them, e.g.
// rmqa::ConsumerImpl at ERROR. They are logged here at DEBUG only, with any
// detail the returned error leaves out.

rmqt::Result<> CompressionTransformerImpl::decompressZstd(
    bsl::shared_ptr<bsl::vector<uint8_t> >& data,
    size_t originalSize)
{
    // Check the size header against the size the frame declares, if any,
    // before allocating it
    const unsigned long long frameSize =
        ZSTD_getFrameContentSize(data->data(), data->size());
    if (frameSize == ZSTD_CONTENTSIZE_ERROR) {
        BALL_LOG_DEBUG << "Decompression failed: payload is not a zstd frame";
        return rmqt::Result<>(
            "Decompression failed: payload is not a zstd frame");
    }
    if (frameSize != ZSTD_CONTENTSIZE_UNKNOWN && frameSize != originalSize) {
        BALL_LOG_DEBUG << "Decompression failed: size header " << originalSize
                       << " does not match the zstd frame size " << frameSize;
        return rmqt::Result<>(
            "Decompression failed: size header does not match the zstd frame "
            "size");
    }

    // A message is compressed into a single frame. ZSTD_decompressDCtx would
    // decompress any frames after it too, so reject them
    const size_t frameCompressedSize =
        ZSTD_findFrameCompressedSize(data->data(), data->size());
    if (ZSTD_isError(frameCompressedSize)) {
        BALL_LOG_DEBUG << "Decompression failed: payload is not a zstd frame";
        return rmqt::Result<>(
            "Decompression failed: payload is not a zstd frame");
    }
    if (frameCompressedSize != data->size()) {
        BALL_LOG_DEBUG
            << "Decompression failed: payload has data after the zstd frame";
        return rmqt::Result<>(
            "Decompression failed: payload has data after the zstd frame");
    }

    bsl::shared_ptr<bsl::vector<uint8_t> > decompressedData;
    try {
        decompressedData =
            bsl::make_shared<bsl::vector<uint8_t> >(originalSize);
    }
    catch (const bsl::bad_alloc&) {
        BALL_LOG_DEBUG << "Decompression failed: unable to allocate "
                       << originalSize << " bytes";
        return rmqt::Result<>("Decompression failed: unable to allocate " +
                              bsl::to_string(originalSize) + " bytes");
    }

    PooledContext<DecompressionContext> context(d_decompressionContexts);
    if (!context->get()) {
        BALL_LOG_DEBUG
            << "Decompression failed: unable to allocate a zstd context";
        return rmqt::Result<>(
            "Decompression failed: unable to allocate a zstd context");
    }

    const size_t decompressedSize =
        ZSTD_decompressDCtx(context->get(),
                            decompressedData->data(),
                            originalSize,
                            data->data(),
                            data->size());
    if (ZSTD_isError(decompressedSize) ||
        (size_t)decompressedSize != originalSize) {
        BALL_LOG_DEBUG << "Decompression failed: "
                       << ZSTD_getErrorName(
                              ZSTD_getErrorCode(decompressedSize));
        return rmqt::Result<>(
            bsl::string("Decompression failed: ") +
            ZSTD_getErrorName(ZSTD_getErrorCode(decompressedSize)));
    }

    // Replace the data with decompressed data
    data = decompressedData;
    return rmqt::Result<>();
}

rmqt::Result<> CompressionTransformerImpl::inverseTransform(
    bsl::shared_ptr<bsl::vector<uint8_t> >& data,
    rmqt::Properties& props)
{
    if (!props.headers) {
        BALL_LOG_DEBUG << "Missing compression headers";
        return rmqt::Result<>("Missing compression headers");
    }

    const rmqt::FieldTable::const_iterator sizeIt =
        props.headers->find("sdk.transform.compression.size");
    if (sizeIt == props.headers->end()) {
        BALL_LOG_DEBUG << "Missing or invalid compression size header";
        return rmqt::Result<>("Missing or invalid compression size header");
    }

    const int64_t originalSize = readCompressedSize(sizeIt->second);

    if (originalSize <= 0) {
        BALL_LOG_DEBUG << "Invalid original size for decompression: "
                       << originalSize;
        return rmqt::Result<>("Invalid original size for decompression: " +
                              bsl::to_string(originalSize));
    }
    // The limit is a size_t, so a size within it also fits in one
    if (static_cast<uint64_t>(originalSize) > d_maxDecompressedSize) {
        BALL_LOG_DEBUG << "Decompression failed: size " << originalSize
                       << " exceeds the limit of " << d_maxDecompressedSize
                       << " bytes";
        return rmqt::Result<>("Decompression failed: size " +
                              bsl::to_string(originalSize) +
                              " exceeds the limit of " +
                              bsl::to_string(d_maxDecompressedSize) + " bytes");
    }

    const rmqt::FieldTable::const_iterator algIt =
        props.headers->find("sdk.transform.compression.alg");
    if (algIt == props.headers->end() || !algIt->second.is<bsl::string>()) {
        BALL_LOG_DEBUG << "Missing or invalid compression algorithm header";
        return rmqt::Result<>(
            "Missing or invalid compression algorithm header");
    }
    const bsl::string compressionAlg = algIt->second.the<bsl::string>();

    rmqt::Result<> result;
    if (compressionAlg == "zstd") {
        result = decompressZstd(data, originalSize);
    }
    else {
        // Unsupported compression algorithm
        BALL_LOG_DEBUG << "Unsupported compression algorithm: "
                       << compressionAlg;
        return rmqt::Result<>("Unsupported compression algorithm: " +
                              compressionAlg);
    }

    if (!result) {
        return result; // Propagate error from decompression
    }

    // Remove compression headers
    props.headers->erase("sdk.transform.compression.alg");
    props.headers->erase("sdk.transform.compression.size");
    return rmqt::Result<>();
}

} // namespace rmqa
} // namespace BloombergLP

#endif // RMQCPP_ENABLE_COMPRESSION
