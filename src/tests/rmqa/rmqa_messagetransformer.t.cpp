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

#include <rmqa_compressiontransformer.h>
#include <rmqp_messagetransformer.h>
#include <rmqt_fieldvalue.h>
#include <rmqt_message.h>
#include <rmqt_result.h>

#include <bdlf_bind.h>
#include <bslma_default.h>
#include <bslmt_threadutil.h>

#include <bsl_cstddef.h>
#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_utility.h>
#include <bsl_vector.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#ifdef RMQCPP_ENABLE_COMPRESSION
#include <zstd.h>
#endif

using namespace BloombergLP;
using namespace rmqa;
using namespace ::testing;

namespace {
class TransformerTester {
  public:
    enum ExpectedResult { SUCCESS, IGNORED, FAILURE };

    static void test(rmqp::MessageTransformer& transformer,
                     const rmqt::Message& message,
                     ExpectedResult expectedResult)
    {
        bsl::shared_ptr<bsl::vector<uint8_t> > data =
            bsl::make_shared<bsl::vector<uint8_t> >(
                message.payload(), message.payload() + message.payloadSize());
        rmqt::Properties props = message.properties();
        if (!props.headers) {
            props.headers = bsl::make_shared<rmqt::FieldTable>();
        }
        rmqt::Result<bool> result = transformer.transform(data, props);
        if (expectedResult == FAILURE) {
            EXPECT_FALSE(result); // Expect failure
            return;
        }
        ASSERT_TRUE(result); // Expect success or ignored
        if (expectedResult == IGNORED) {
            EXPECT_FALSE(*result.value()); // Task ignored
            return;
        }
        ASSERT_TRUE(*result.value()); // Task succeeded

        rmqt::Result<> inverseResult =
            transformer.inverseTransform(data, props);
        ASSERT_TRUE(inverseResult);

        bsl::vector<uint8_t> originalData(
            message.payload(), message.payload() + message.payloadSize());
        EXPECT_EQ(*data, originalData);
        if (!message.properties().headers) {
            // original headers empty --> new headers should be empty too
            EXPECT_TRUE(!props.headers || props.headers->empty());
        }
        else {
            // otherwise they better exist
            ASSERT_TRUE(props.headers);
            EXPECT_EQ(props, message.properties());
        }
    }
};

// Basic transform that reverse the payload to test for message integrity
// and correctness of the transformation.
class BasicMessageTransform : public rmqp::MessageTransformer {
  public:
    rmqt::Result<bool> transform(bsl::shared_ptr<bsl::vector<uint8_t> >& data,
                                 rmqt::Properties&) BSLS_KEYWORD_OVERRIDE
    {
        for (size_t i = 0; i < data->size() / 2; ++i) {
            uint8_t tmp                   = (*data)[i];
            (*data)[i]                    = (*data)[data->size() - 1 - i];
            (*data)[data->size() - 1 - i] = tmp;
        }
        return rmqt::Result<bool>(bsl::make_shared<bool>(true));
    }

    rmqt::Result<>
    inverseTransform(bsl::shared_ptr<bsl::vector<uint8_t> >& data,
                     rmqt::Properties& props) BSLS_KEYWORD_OVERRIDE
    {
        transform(data, props);
        return rmqt::Result<>();
    }

    bsl::string name() const BSLS_KEYWORD_OVERRIDE
    {
        return "BasicMessageTransform";
    }
};
} // namespace

TEST(MessageBuilderTests, BasicTransformIsValid)
{
    // Build the message
    bsl::string s = "[1, 2, 3]";
    rmqt::Message message(
        bsl::make_shared<bsl::vector<uint8_t> >(s.cbegin(), s.cend()));

    // Test
    BasicMessageTransform transformer;
    TransformerTester::test(transformer, message, TransformerTester::SUCCESS);
}

#ifdef RMQCPP_ENABLE_COMPRESSION
TEST(MessageBuilderTests, CompressionTransformIsValid)
{
    // Build the messages
    bsl::string s1 = "[1, 2, 3]";
    rmqt::Message msg1(
        bsl::make_shared<bsl::vector<uint8_t> >(s1.cbegin(), s1.cend()));

    bsl::string s2 = "lorem ipsum dolor sit amet" + bsl::string(16 * 1024, 'x');
    rmqt::Message msg2(
        bsl::make_shared<bsl::vector<uint8_t> >(s2.cbegin(), s2.cend()));

    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();

    // Small messages should not be compressed
    TransformerTester::test(
        *transformer.value(), msg1, TransformerTester::IGNORED);

    // While larger ones should
    TransformerTester::test(
        *transformer.value(), msg2, TransformerTester::SUCCESS);
}

TEST(MessageBuilderTests, ChainedCompressionIsValid)
{
    // Setup
    bsl::string s = "lorem ipsum dolor sit amet" + bsl::string(16 * 1024, 'x');
    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(s.cbegin(), s.cend());
    rmqt::Properties props = rmqt::Message(data).properties();
    props.headers          = bsl::make_shared<rmqt::FieldTable>();

    // Build message
    BasicMessageTransform t1;
    rmqt::Result<rmqp::MessageTransformer> t2 =
        rmqa::CompressionTransformer::create();
    ASSERT_TRUE(t2);

    t1.transform(data, props);
    EXPECT_THAT(data->size(), Eq(s.size()));
    EXPECT_THAT((*data)[0], Eq('x'));
    t2.value()->transform(data, props);
    EXPECT_THAT(data->size(), Lt(s.size()));

    // Unbuild message
    t2.value()->inverseTransform(data, props);
    EXPECT_THAT(data->size(), Eq(s.size()));
    EXPECT_THAT((*data)[0], Eq('x'));
    t1.inverseTransform(data, props);
    EXPECT_THAT(data->size(), Eq(s.size()));
    for (uint64_t i = 0; i < data->size(); ++i) {
        EXPECT_THAT((*data)[i], Eq(s[i]));
    }
}

TEST(MessageBuilderTests, IncompressibleDataIsNotCompressed)
{
    // Pseudo-random bytes do not compress
    bsl::vector<uint8_t> bytes(16 * 1024);
    uint32_t state = 12345;
    for (size_t i = 0; i < bytes.size(); ++i) {
        state    = state * 1103515245 + 12345;
        bytes[i] = static_cast<uint8_t>(state >> 16);
    }
    rmqt::Message message(
        bsl::make_shared<bsl::vector<uint8_t> >(bytes.begin(), bytes.end()));

    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();

    TransformerTester::test(
        *transformer.value(), message, TransformerTester::IGNORED);
}

TEST(MessageBuilderTests, DecompressionAcceptsNarrowSizeHeader)
{
    bsl::string s = bsl::string(16 * 1024, 'x');
    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(s.cbegin(), s.cend());
    rmqt::Properties props;
    props.headers = bsl::make_shared<rmqt::FieldTable>();

    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();
    ASSERT_TRUE(transformer.value()->transform(data, props));

    (*props.headers)["sdk.transform.compression.size"] =
        rmqt::FieldValue(static_cast<int32_t>(s.size()));

    EXPECT_TRUE(transformer.value()->inverseTransform(data, props));
    EXPECT_THAT(*data, Eq(bsl::vector<uint8_t>(s.cbegin(), s.cend())));
}

TEST(MessageBuilderTests, CompressionAllocatesMissingHeaders)
{
    bsl::string s = bsl::string(16 * 1024, 'x');
    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(s.cbegin(), s.cend());
    rmqt::Properties props;
    ASSERT_FALSE(props.headers);

    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();

    rmqt::Result<bool> result = transformer.value()->transform(data, props);
    ASSERT_TRUE(result);
    EXPECT_TRUE(*result.value());
    ASSERT_TRUE(props.headers);

    EXPECT_TRUE(transformer.value()->inverseTransform(data, props));
    EXPECT_THAT(*data, Eq(bsl::vector<uint8_t>(s.cbegin(), s.cend())));
}

TEST(MessageBuilderTests, DecompressionWithoutHeadersFails)
{
    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(10, 'x');
    rmqt::Properties props;

    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();

    EXPECT_FALSE(transformer.value()->inverseTransform(data, props));
}

TEST(MessageBuilderTests, DecompressionRejectsMismatchedSizeHeader)
{
    bsl::string s = bsl::string(16 * 1024, 'x');
    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(s.cbegin(), s.cend());
    rmqt::Properties props;

    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();
    ASSERT_TRUE(transformer.value()->transform(data, props));

    // Must be rejected before allocating
    (*props.headers)["sdk.transform.compression.size"] =
        rmqt::FieldValue(static_cast<int64_t>(s.size() + 1));
    const bsl::vector<uint8_t> compressed = *data;

    rmqt::Result<> result = transformer.value()->inverseTransform(data, props);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error(), HasSubstr("does not match the zstd frame"));
    EXPECT_THAT(*data, Eq(compressed));
}

namespace {
/// Return `s` compressed into a zstd frame which does not declare its size
bsl::vector<uint8_t> compressWithoutContentSize(const bsl::string& s)
{
    ZSTD_CCtx* context = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(context, ZSTD_c_contentSizeFlag, 0);
    bsl::vector<uint8_t> frame(ZSTD_compressBound(s.size()));
    const size_t size =
        ZSTD_compress2(context, frame.data(), frame.size(), s.data(), s.size());
    ZSTD_freeCCtx(context);
    EXPECT_FALSE(ZSTD_isError(size));
    frame.resize(size);
    return frame;
}

rmqt::Properties compressionHeaders(int64_t size)
{
    rmqt::Properties props;
    props.headers = bsl::make_shared<rmqt::FieldTable>();
    (*props.headers)["sdk.transform.compression.alg"] =
        rmqt::FieldValue(bsl::string("zstd"));
    (*props.headers)["sdk.transform.compression.size"] = rmqt::FieldValue(size);
    return props;
}
} // namespace

TEST(MessageBuilderTests, DecompressionAcceptsFrameWithoutContentSize)
{
    const bsl::string s = bsl::string(16 * 1024, 'x');
    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(compressWithoutContentSize(s));
    rmqt::Properties props = compressionHeaders(s.size());

    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();

    EXPECT_TRUE(transformer.value()->inverseTransform(data, props));
    EXPECT_THAT(*data, Eq(bsl::vector<uint8_t>(s.cbegin(), s.cend())));
}

TEST(MessageBuilderTests, DecompressionRejectsSizeAboveLimit)
{
    const bsl::string s = bsl::string(16 * 1024, 'x');

    // A frame which does not declare its size can not be checked against
    // the size header, so only the limit stops a large allocation
    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(compressWithoutContentSize(s));
    rmqt::Properties props = compressionHeaders(static_cast<int64_t>(1) << 40);
    const bsl::vector<uint8_t> received = *data;

    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();
    rmqt::Result<> result = transformer.value()->inverseTransform(data, props);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error(), HasSubstr("exceeds the limit"));
    EXPECT_THAT(*data, Eq(received));

    // A matching frame and size header are still subject to the limit
    rmqt::Result<rmqp::MessageTransformer> limited =
        rmqa::CompressionTransformer::create(s.size() - 1);
    data  = bsl::make_shared<bsl::vector<uint8_t> >(s.cbegin(), s.cend());
    props = rmqt::Properties();
    ASSERT_TRUE(transformer.value()->transform(data, props));
    result = limited.value()->inverseTransform(data, props);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error(), HasSubstr("exceeds the limit"));

    // Up to the limit is accepted
    limited = rmqa::CompressionTransformer::create(s.size());
    EXPECT_TRUE(limited.value()->inverseTransform(data, props));
    EXPECT_THAT(*data, Eq(bsl::vector<uint8_t>(s.cbegin(), s.cend())));
}

TEST(MessageBuilderTests, CompressionSkipsDataAboveLimit)
{
    const bsl::string s = bsl::string(16 * 1024, 'x');
    rmqt::Message message(
        bsl::make_shared<bsl::vector<uint8_t> >(s.cbegin(), s.cend()));

    // A consumer with the same limit could not decompress it
    rmqt::Result<rmqp::MessageTransformer> limited =
        rmqa::CompressionTransformer::create(s.size() - 1);
    TransformerTester::test(
        *limited.value(), message, TransformerTester::IGNORED);

    // Up to the limit is compressed
    limited = rmqa::CompressionTransformer::create(s.size());
    TransformerTester::test(
        *limited.value(), message, TransformerTester::SUCCESS);
}

TEST(MessageBuilderTests, CreateRejectsLimitBelowMinimumCompressedSize)
{
    EXPECT_FALSE(rmqa::CompressionTransformer::create(
        rmqa::CompressionTransformer::k_MIN_COMPRESSED_SIZE - 1));
    EXPECT_FALSE(rmqa::CompressionTransformer::create(0));
    EXPECT_TRUE(rmqa::CompressionTransformer::create(
        rmqa::CompressionTransformer::k_MIN_COMPRESSED_SIZE));
}

TEST(MessageBuilderTests, CompressionCompressesFromMinimumSize)
{
    const bsl::size_t minSize =
        rmqa::CompressionTransformer::k_MIN_COMPRESSED_SIZE;
    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();

    const rmqt::Message below(
        bsl::make_shared<bsl::vector<uint8_t> >(minSize - 1, 'x'));
    TransformerTester::test(
        *transformer.value(), below, TransformerTester::IGNORED);

    const rmqt::Message atMinimum(
        bsl::make_shared<bsl::vector<uint8_t> >(minSize, 'x'));
    TransformerTester::test(
        *transformer.value(), atMinimum, TransformerTester::SUCCESS);
}

TEST(MessageBuilderTests, CompressedDataHasNoUnusedCapacity)
{
    const bsl::string s = bsl::string(16 * 1024, 'x');
    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(s.cbegin(), s.cend());
    rmqt::Properties props;

    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();
    rmqt::Result<bool> result = transformer.value()->transform(data, props);
    ASSERT_TRUE(result);
    ASSERT_TRUE(*result.value());
    EXPECT_THAT(data->capacity(), Eq(data->size()));
}

TEST(MessageBuilderTests, DecompressionRejectsDataAfterFrame)
{
    const bsl::string s              = bsl::string(16 * 1024, 'x');
    const bsl::vector<uint8_t> frame = compressWithoutContentSize(s);

    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();

    // Trailing bytes
    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(frame);
    data->push_back('j');
    rmqt::Properties props        = compressionHeaders(s.size());
    bsl::vector<uint8_t> received = *data;
    rmqt::Result<> result = transformer.value()->inverseTransform(data, props);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error(), HasSubstr("data after the zstd frame"));
    EXPECT_THAT(*data, Eq(received));

    // A second frame, even though together they decompress to the size
    data = bsl::make_shared<bsl::vector<uint8_t> >(frame);
    data->insert(data->end(), frame.begin(), frame.end());
    props    = compressionHeaders(2 * s.size());
    received = *data;
    result   = transformer.value()->inverseTransform(data, props);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error(), HasSubstr("data after the zstd frame"));
    EXPECT_THAT(*data, Eq(received));
}

TEST(MessageBuilderTests, CompressionReplacesExistingHeaders)
{
    const bsl::string s = bsl::string(16 * 1024, 'x');
    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(s.cbegin(), s.cend());
    rmqt::Properties props;
    props.headers = bsl::make_shared<rmqt::FieldTable>();
    (*props.headers)["sdk.transform.compression.alg"] =
        rmqt::FieldValue(bsl::string("lz4"));
    (*props.headers)["sdk.transform.compression.size"] =
        rmqt::FieldValue(static_cast<int64_t>(5));

    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();

    rmqt::Result<bool> result = transformer.value()->transform(data, props);
    ASSERT_TRUE(result);
    EXPECT_TRUE(*result.value());
    EXPECT_THAT(
        (*props.headers)["sdk.transform.compression.alg"].the<bsl::string>(),
        Eq("zstd"));
    EXPECT_THAT(
        (*props.headers)["sdk.transform.compression.size"].the<int64_t>(),
        Eq(static_cast<int64_t>(s.size())));

    EXPECT_TRUE(transformer.value()->inverseTransform(data, props));
    EXPECT_THAT(*data, Eq(bsl::vector<uint8_t>(s.cbegin(), s.cend())));
}

TEST(MessageBuilderTests, CompressionFromMultipleThreads)
{
    rmqt::Result<rmqp::MessageTransformer> transformer =
        rmqa::CompressionTransformer::create();

    struct Worker {
        static void run(rmqp::MessageTransformer* transformer, bool* ok)
        {
            *ok = true;
            for (int i = 0; i < 200; ++i) {
                bsl::string s = bsl::to_string(i) + bsl::string(16 * 1024, 'y');
                bsl::shared_ptr<bsl::vector<uint8_t> > data =
                    bsl::make_shared<bsl::vector<uint8_t> >(s.cbegin(),
                                                            s.cend());
                rmqt::Properties props;
                props.headers        = bsl::make_shared<rmqt::FieldTable>();
                rmqt::Result<bool> r = transformer->transform(data, props);
                if (!r || !*r.value() ||
                    !transformer->inverseTransform(data, props) ||
                    *data != bsl::vector<uint8_t>(s.cbegin(), s.cend())) {
                    *ok = false;
                }
            }
        }
    };

    const int k_NUM_THREADS = 8;
    bslmt::ThreadUtil::Handle handles[k_NUM_THREADS];
    bool ok[k_NUM_THREADS];
    for (int i = 0; i < k_NUM_THREADS; ++i) {
        ASSERT_EQ(0,
                  bslmt::ThreadUtil::createWithAllocator(
                      &handles[i],
                      bdlf::BindUtil::bind(
                          &Worker::run, transformer.value().get(), &ok[i]),
                      bslma::Default::globalAllocator()));
    }
    for (int i = 0; i < k_NUM_THREADS; ++i) {
        bslmt::ThreadUtil::join(handles[i]);
        EXPECT_TRUE(ok[i]);
    }
}
#endif // RMQCPP_ENABLE_COMPRESSION

TEST(MessageBuilderTests, ChainedTransformIsValid)
{
    // Setup
    bsl::string s = "lorem ipsum dolor sit amet" + bsl::string(16 * 1024, 'x');
    bsl::shared_ptr<bsl::vector<uint8_t> > data =
        bsl::make_shared<bsl::vector<uint8_t> >(s.cbegin(), s.cend());
    rmqt::Properties props = rmqt::Message(data).properties();
    props.headers          = bsl::make_shared<rmqt::FieldTable>();

    // Build message
    BasicMessageTransform t1;

    t1.transform(data, props);
    t1.transform(data, props);
    EXPECT_THAT(data->size(), Eq(s.size()));
    for (uint64_t i = 0; i < data->size(); ++i) {
        EXPECT_THAT((*data)[i], Eq(s[i]));
    }

    // Unbuild message
    t1.inverseTransform(data, props);
    t1.inverseTransform(data, props);
    EXPECT_THAT(data->size(), Eq(s.size()));
    for (uint64_t i = 0; i < data->size(); ++i) {
        EXPECT_THAT((*data)[i], Eq(s[i]));
    }
}
