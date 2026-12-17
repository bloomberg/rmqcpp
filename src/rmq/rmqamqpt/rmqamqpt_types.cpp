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

#include <rmqamqpt_types.h>

#include <rmqamqpt_constants.h>
#include <rmqamqpt_fieldvalue.h>

#include <rmqt_fieldvalue.h>

#include <ball_log.h>
#include <bdlb_bigendian.h>
#include <bdlt_epochutil.h>
#include <bsls_assert.h>
#include <bsls_review.h>

#include <bsl_algorithm.h>
#include <bsl_cstddef.h>
#include <bsl_cstring.h>
#include <bsl_memory.h>
#include <bsl_utility.h>

namespace BloombergLP {
namespace rmqamqpt {

BALL_LOG_SET_NAMESPACE_CATEGORY("RMQAMQPT.TYPES")

namespace {

bool skipNestedFieldValue(rmqamqpt::Buffer* buffer)
{
    bsl::uint8_t typeByte = 0;
    if (!buffer->copy<bsl::uint8_t>(&typeByte) ||
        (typeByte != rmqamqpt::FieldValue::FIELD_TABLE &&
         typeByte != rmqamqpt::FieldValue::FIELD_ARRAY)) {
        return false;
    }

    bsl::uint32_t length = 0;
    if (!buffer->copy<bdlb::BigEndianUint32>(&length) ||
        length > buffer->available()) {
        return false;
    }

    buffer->skip(length);
    return true;
}

template <typename T>
bool decodeString(bsl::string* string, rmqamqpt::Buffer* buffer)
{
    BSLS_ASSERT(string);
    BSLMF_ASSERT(sizeof(T) == sizeof(bsl::uint8_t) ||
                 sizeof(T) == sizeof(bsl::uint32_t));

    T stringLength = T();
    if (!buffer->copy<T>(&stringLength)) {
        BALL_LOG_ERROR << "Not enough data to read string length";

        return false;
    }

    if (stringLength > buffer->available()) {

        BALL_LOG_ERROR << "Not enough data to read string of length: "
                       << static_cast<unsigned int>(stringLength);
        return false;
    }

    rmqamqpt::Buffer stringBuffer = buffer->consume(stringLength);
    string->assign(reinterpret_cast<const char*>(stringBuffer.ptr()),
                   stringBuffer.available());
    return true;
}

} // namespace

bool Types::decodeLongString(bsl::string* string, rmqamqpt::Buffer* buffer)
{
    return decodeString<bdlb::BigEndianUint32>(string, buffer);
}

bool Types::decodeShortString(bsl::string* string, rmqamqpt::Buffer* buffer)
{
    return decodeString<bsl::uint8_t>(string, buffer);
}

void Types::encodeLongString(Writer& output, const bsl::string& s)
{
    Types::write(output, bdlb::BigEndianUint32::make(s.size()));
    if (!s.empty()) {
        output.write(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }
}

void Types::encodeShortString(Writer& output, const bsl::string& s)
{
    // Truncate short strings longer than 255 characters
    const bsl::size_t sendSize = bsl::min(s.size(), bsl::size_t(255));

    Types::write(output, static_cast<bsl::uint8_t>(sendSize));
    if (!s.empty()) {
        output.write(reinterpret_cast<const uint8_t*>(s.data()), sendSize);
    }
}

bool Types::decodeByteVector(bsl::vector<bsl::uint8_t>* vector,
                             rmqamqpt::Buffer* buffer,
                             bsl::size_t bytes)
{
    BSLS_ASSERT(vector);

    if (bytes > buffer->available()) {
        return false;
    }

    if (bytes > 0) {
        rmqamqpt::Buffer::const_pointer ptr = buffer->ptr();
        vector->assign(ptr, ptr + bytes);
        buffer->skip(bytes);
    }
    else {
        vector->clear();
    }
    return true;
}

void Types::encodeByteVector(Writer& output, const bsl::vector<bsl::uint8_t>& v)
{
    if (!v.empty()) {
        output.write(v.data(), v.size());
    }
}

bool Types::decodeFieldValue(rmqt::FieldValue* outValue,
                             rmqamqpt::Buffer* buffer)
{
    return decodeFieldValueAtDepth(outValue, buffer, 0) == DECODED;
}

Types::DecodeResult Types::decodeFieldValueAtDepth(rmqt::FieldValue* outValue,
                                                   rmqamqpt::Buffer* buffer,
                                                   int depth)
{
    BSLS_ASSERT(outValue);

    BSLMF_ASSERT(sizeof(bsl::int8_t) == 1);
    BSLMF_ASSERT(sizeof(bsl::uint8_t) == 1);

    BSLMF_ASSERT(sizeof(short) == 2);
    BSLMF_ASSERT(sizeof(bdlb::BigEndianInt16) == sizeof(short));

    BSLMF_ASSERT(sizeof(int) == 4);
    BSLMF_ASSERT(sizeof(bdlb::BigEndianInt32) == sizeof(int));

    BSLMF_ASSERT(sizeof(bsl::int64_t) == 8);
    BSLMF_ASSERT(sizeof(bdlb::BigEndianInt64) == sizeof(bsl::int64_t));

    BSLMF_ASSERT(sizeof(unsigned short) == 2);
    BSLMF_ASSERT(sizeof(bdlb::BigEndianUint16) == sizeof(unsigned short));

    BSLMF_ASSERT(sizeof(unsigned int) == 4);
    BSLMF_ASSERT(sizeof(bdlb::BigEndianUint32) == sizeof(unsigned int));

    BSLMF_ASSERT(sizeof(bsl::uint64_t) == 8);
    BSLMF_ASSERT(sizeof(bdlb::BigEndianUint64) == sizeof(bsl::uint64_t));

    BSLMF_ASSERT(sizeof(float) == sizeof(bdlb::BigEndianUint32));
    BSLMF_ASSERT(sizeof(double) == sizeof(bdlb::BigEndianUint64));

    bsl::uint8_t typeByte = 0;
    if (!buffer->copy<bsl::uint8_t>(&typeByte)) {
        return MALFORMED;
    }

    const rmqamqpt::FieldValue::Type type =
        static_cast<rmqamqpt::FieldValue::Type>(typeByte);

    switch (type) {
        case rmqamqpt::FieldValue::BOOLEAN: {
            bsl::uint8_t val = 0;
            if (!buffer->copy<bsl::uint8_t>(&val)) {
                return MALFORMED;
            }
            *outValue = rmqt::FieldValue(val != 0);
        } break;
        case rmqamqpt::FieldValue::SHORT_SHORT_INT: {
            bsl::int8_t val = 0;
            if (!buffer->copy<bsl::int8_t>(&val)) {
                return MALFORMED;
            }
            *outValue = val;
        } break;
        case rmqamqpt::FieldValue::SHORT_SHORT_UINT: {
            bsl::uint8_t val = 0;
            if (!buffer->copy<bsl::uint8_t>(&val)) {
                return MALFORMED;
            }
            *outValue = val;
        } break;
        case rmqamqpt::FieldValue::SHORT_INT: {
            bsl::int16_t val = 0;
            if (!buffer->copy<bdlb::BigEndianInt16>(&val)) {
                return MALFORMED;
            }
            *outValue = val;
        } break;
        case rmqamqpt::FieldValue::SHORT_UINT: {
            bsl::uint16_t val = 0;
            if (!buffer->copy<bdlb::BigEndianUint16>(&val)) {
                return MALFORMED;
            }
            *outValue = val;
        } break;
        case rmqamqpt::FieldValue::LONG_INT: {
            bsl::int32_t val = 0;
            if (!buffer->copy<bdlb::BigEndianInt32>(&val)) {
                return MALFORMED;
            }
            *outValue = val;
        } break;
        case rmqamqpt::FieldValue::LONG_UINT: {
            bsl::uint32_t val = 0;
            if (!buffer->copy<bdlb::BigEndianUint32>(&val)) {
                return MALFORMED;
            }
            *outValue = val;
        } break;
        case rmqamqpt::FieldValue::AMQP_SPEC_LONG_LONG_INT: {
            bsl::int64_t val = 0;
            if (!buffer->copy<bdlb::BigEndianInt64>(&val)) {
                return MALFORMED;
            }
            *outValue = val;
        } break;
        case rmqamqpt::FieldValue::RABBIT_SPEC_LONG_LONG_INT: {
            // https://www.rabbitmq.com/amqp-0-9-1-errata.html
            // RabbitMQ actually expects signed 64bit integer to be sent with
            // the 'l' flag, whereas the amqp 0.9.1 spec uses 'L'. The amqp
            // 0.9.1 spec uses 'l' for unsigned 64bit integers. rmqcpp does not
            // support unsigned 64bit integers, like RabbitMQ. But we decode
            // both 'L' and 'l' to signed 64bit integers for internal backwards
            // compatibility reasons.
            bsl::int64_t val = 0;
            if (!buffer->copy<bdlb::BigEndianInt64>(&val)) {
                return MALFORMED;
            }
            *outValue = val;
        } break;
        case rmqamqpt::FieldValue::FLOAT: {
            bsl::uint32_t temp = 0;
            if (!buffer->copy<bdlb::BigEndianUint32>(&temp)) {
                return MALFORMED;
            }
            float floatValue;
            bsl::memcpy(&floatValue, &temp, sizeof(floatValue));
            *outValue = floatValue;
        } break;
        case rmqamqpt::FieldValue::DOUBLE: {
            bsl::uint64_t temp = 0;
            if (!buffer->copy<bdlb::BigEndianUint64>(&temp)) {
                return MALFORMED;
            }
            double doubleValue;
            bsl::memcpy(&doubleValue, &temp, sizeof(doubleValue));
            *outValue = doubleValue;
        } break;
        case rmqamqpt::FieldValue::DECIMAL: {
            // TODO Handle Decimal. Consume the field so that whatever
            // follows it in the table still decodes. The value is left
            // unset, which is indistinguishable from a NO_FIELD ('V')
            // value, so re-encoding these headers writes the field back
            // out as 'V' and the decimal is lost.
            if (buffer->available() < Constants::DECIMAL_OCTETS) {
                return MALFORMED;
            }
            buffer->skip(Constants::DECIMAL_OCTETS);

            BALL_LOG_ERROR << "Received unsupported decimal type";
            outValue->reset();
        } break;
        case rmqamqpt::FieldValue::LONG_STRING: {
            bsl::string val;
            if (!decodeLongString(&val, buffer)) {
                return MALFORMED;
            }
            *outValue = val;
        } break;
        case rmqamqpt::FieldValue::BYTE_ARRAY: {
            bsl::uint32_t arraySize = 0;
            if (!buffer->copy<bdlb::BigEndianUint32>(&arraySize)) {
                return MALFORMED;
            }
            bsl::vector<bsl::uint8_t> val;
            if (!decodeByteVector(&val, buffer, arraySize)) {
                return MALFORMED;
            }
            *outValue = val;
        } break;
        case rmqamqpt::FieldValue::FIELD_ARRAY: {
            bsl::shared_ptr<rmqt::FieldArray> val =
                bsl::make_shared<rmqt::FieldArray>();
            const DecodeResult result =
                decodeFieldArrayAtDepth(val.get(), buffer, depth);
            if (result != DECODED) {
                return result;
            }
            *outValue = val;
        } break;
        case rmqamqpt::FieldValue::TIMESTAMP: {
            bsl::optional<bdlt::Datetime> timestamp;
            if (!decodeTimestamp(&timestamp, buffer)) {
                return MALFORMED;
            }
            if (timestamp.has_value()) {
                *outValue = timestamp.value();
            }
            else {
                outValue->reset();
            }
        } break;
        case rmqamqpt::FieldValue::FIELD_TABLE: {
            bsl::shared_ptr<rmqt::FieldTable> table =
                bsl::make_shared<rmqt::FieldTable>();
            const DecodeResult result =
                decodeFieldTableAtDepth(table.get(), buffer, depth);
            if (result != DECODED) {
                return result;
            }
            *outValue = table;
        } break;
        case rmqamqpt::FieldValue::NO_FIELD: {
            // There is no value to return.
            outValue->reset();
        } break;
        default: {
            return MALFORMED;
        }
    }

    return DECODED;
}

class FieldValueEncoder {
  public:
  private:
    Writer& output;

  public:
    explicit FieldValueEncoder(Writer& output)
    : output(output)
    {
    }

    void operator()(bool val) const
    {
        Types::write(output, FieldValue::BOOLEAN);
        Types::write(output, val);
    }
    void operator()(bsl::uint8_t val) const
    {
        Types::write(output, FieldValue::SHORT_SHORT_UINT);
        Types::write(output, val);
    }
    void operator()(bsl::int8_t val) const
    {
        Types::write(output, FieldValue::SHORT_SHORT_INT);
        Types::write(output, val);
    }
    void operator()(bsl::int16_t val) const
    {
        Types::write(output, FieldValue::SHORT_INT);
        Types::write(output, bdlb::BigEndianInt16::make(val));
    }
    void operator()(bsl::uint16_t val) const
    {
        Types::write(output, FieldValue::SHORT_UINT);
        Types::write(output, bdlb::BigEndianUint16::make(val));
    }
    void operator()(bsl::int32_t val) const
    {
        Types::write(output, FieldValue::LONG_INT);
        Types::write(output, bdlb::BigEndianInt32::make(val));
    }
    void operator()(bsl::uint32_t val) const
    {
        Types::write(output, FieldValue::LONG_UINT);
        Types::write(output, bdlb::BigEndianUint32::make(val));
    }
    void operator()(bsl::int64_t val) const
    {
        Types::write(output, FieldValue::RABBIT_SPEC_LONG_LONG_INT);
        Types::write(output, bdlb::BigEndianInt64::make(val));
    }
    void operator()(bsl::uint64_t val) const
    {
        // unsigned long long field type is not supported inside field table by
        // RabbitMQ: https://www.rabbitmq.com/amqp-0-9-1-errata.html
        // But for backward compatible changes we are still going to encode this
        // as unsigned long long int. And decoding will always be signed long
        // long int.
        Types::write(output, FieldValue::RABBIT_SPEC_LONG_LONG_INT);
        Types::write(output, bdlb::BigEndianUint64::make(val));
    }
    void operator()(float val) const
    {
        bsl::uint32_t temp;
        bsl::memcpy(&temp, &val, sizeof(val));

        Types::write(output, FieldValue::FLOAT);
        Types::write(output, bdlb::BigEndianUint32::make(temp));
    }
    void operator()(double val) const
    {
        bsl::uint64_t temp;
        bsl::memcpy(&temp, &val, sizeof(val));

        Types::write(output, FieldValue::DOUBLE);
        Types::write(output, bdlb::BigEndianUint64::make(temp));
    }
    void operator()(const rmqt::ShortString& str) const
    {
        // short string field type is not supported inside field table by
        // RabbitMQ. So we will encode a short string as a long string:
        // https://www.rabbitmq.com/amqp-0-9-1-errata.html
        Types::write(output, FieldValue::LONG_STRING);
        Types::encodeLongString(output, str);
    }
    void operator()(const bsl::string& str) const
    {
        Types::write(output, FieldValue::LONG_STRING);
        Types::encodeLongString(output, str);
    }
    void operator()(const bsl::vector<bsl::uint8_t>& array) const
    {
        Types::write(output, FieldValue::BYTE_ARRAY);
        Types::write(output, bdlb::BigEndianUint32::make(array.size()));
        Types::encodeByteVector(output, array);
    }
    void operator()(const bsl::shared_ptr<rmqt::FieldArray>& array) const
    {
        Types::write(output, FieldValue::FIELD_ARRAY);
        Types::encodeFieldArray(output, *array);
    }
    void operator()(const bsl::shared_ptr<rmqt::FieldTable>& table) const
    {
        Types::write(output, FieldValue::FIELD_TABLE);
        Types::encodeFieldTable(output, *table);
    }
    void operator()(const bdlt::Datetime& dt) const
    {
        Types::write(output, FieldValue::TIMESTAMP);
        Types::encodeTimestamp(output, dt);
    }
    void operator()(const bslmf::Nil&) const
    {
        Types::write(output, FieldValue::NO_FIELD);
    }
};

void Types::encodeFieldValue(Writer& output, const rmqt::FieldValue& fv)
{
    fv.apply(FieldValueEncoder(output));
}

bool Types::decodeFieldArray(rmqt::FieldArray* fieldArray,
                             rmqamqpt::Buffer* buffer)
{
    return decodeFieldArrayAtDepth(fieldArray, buffer, 0) == DECODED;
}

Types::DecodeResult Types::decodeFieldArrayAtDepth(rmqt::FieldArray* fieldArray,
                                                   rmqamqpt::Buffer* buffer,
                                                   int depth)
{
    BSLS_ASSERT(fieldArray);

    if (depth > FieldValueUtil::maxNestingDepth()) {
        BALL_LOG_ERROR << "Field array nested more than "
                       << FieldValueUtil::maxNestingDepth() << " levels deep";
        return NESTED_TOO_DEEP;
    }

    bsl::uint32_t arrayLength = 0;
    if (!buffer->copy<bdlb::BigEndianUint32>(&arrayLength)) {
        BALL_LOG_ERROR << "Not enough data to read field array size field, "
                          "available: "
                       << buffer->available();
        return MALFORMED;
    }

    if (arrayLength > buffer->available()) {
        BALL_LOG_ERROR << "Not enough data to read field array of size: "
                       << arrayLength << " available: " << buffer->available();
        return MALFORMED;
    }

    rmqamqpt::Buffer arrayBuffer = buffer->consume(arrayLength);
    while (arrayBuffer.available() > 0) {
        rmqt::FieldValue value;
        const DecodeResult valueResult =
            decodeFieldValueAtDepth(&value, &arrayBuffer, depth + 1);
        if (valueResult != DECODED) {
            return valueResult;
        }

        fieldArray->push_back(value);
    }

    return DECODED;
}

void Types::encodeFieldArray(Writer& output, const rmqt::FieldArray& v)
{
    const bsl::size_t hostOrderLen =
        rmqamqpt::FieldValueUtil::fieldArrayContentsEncodedSize(v);

    Types::write(output, bdlb::BigEndianUint32::make(hostOrderLen));

    const bsl::size_t numItems = v.size();
    for (bsl::size_t i = 0; i < numItems; ++i) {
        encodeFieldValue(output, v[i]);
    }
}

bool Types::decodeFieldTable(rmqt::FieldTable* table, rmqamqpt::Buffer* buffer)
{
    return decodeFieldTableReportingDepth(table, buffer) == DECODED;
}

Types::DecodeResult
Types::decodeFieldTableReportingDepth(rmqt::FieldTable* table,
                                      rmqamqpt::Buffer* buffer)
{
    return decodeFieldTableAtDepth(table, buffer, 0);
}

Types::DecodeResult Types::decodeFieldTableAtDepth(rmqt::FieldTable* table,
                                                   rmqamqpt::Buffer* buffer,
                                                   int depth)
{
    BSLS_ASSERT(table);

    if (depth > FieldValueUtil::maxNestingDepth()) {
        BALL_LOG_ERROR << "Field table nested more than "
                       << FieldValueUtil::maxNestingDepth() << " levels deep";
        return NESTED_TOO_DEEP;
    }

    bsl::uint32_t fieldTableLength = 0;
    if (!buffer->copy<bdlb::BigEndianUint32>(&fieldTableLength)) {
        BALL_LOG_ERROR << "Not enough data to read table size field, "
                          "available: "
                       << buffer->available();
        return MALFORMED;
    }

    if (fieldTableLength > buffer->available()) {
        BALL_LOG_ERROR << "Not enough data to read table size: "
                       << fieldTableLength
                       << " available: " << buffer->available();
        return MALFORMED;
    }

    DecodeResult tableResult = DECODED;
    rmqamqpt::Buffer tBuffer = buffer->consume(fieldTableLength);
    while (tBuffer.available() > 0) {
        bsl::string fieldName;
        if (!decodeShortString(&fieldName, &tBuffer)) {
            BALL_LOG_ERROR << "Cannot read Field name";
            return MALFORMED;
        }

        rmqt::FieldValue value;
        rmqamqpt::Buffer valueBuffer(tBuffer);
        const DecodeResult valueResult =
            decodeFieldValueAtDepth(&value, &valueBuffer, depth + 1);
        if (valueResult == NESTED_TOO_DEEP && depth == 0) {
            if (!skipNestedFieldValue(&tBuffer)) {
                BALL_LOG_ERROR << "Cannot skip Field value: " << fieldName;
                return MALFORMED;
            }
            tableResult = NESTED_TOO_DEEP;
            continue;
        }
        if (valueResult == MALFORMED) {
            BALL_LOG_ERROR << "Cannot read Field value: " << fieldName;
        }
        if (valueResult != DECODED) {
            return valueResult;
        }
        tBuffer.skip(tBuffer.available() - valueBuffer.available());

        const bsl::pair<rmqt::FieldTable::iterator, bool> result =
            table->insert(bsl::make_pair(fieldName, value));

        if (!result.second) {
            BALL_LOG_ERROR << "Duplicate FieldTable key [" << fieldName
                           << "]. Using value [" << result.first->second
                           << "], dropping [" << value << "]";
        }
    }
    return tableResult;
}

void Types::encodeFieldTable(Writer& output, const rmqt::FieldTable& table)
{
    Types::write(
        output,
        bdlb::BigEndianUint32::make(FieldValueUtil::encodedTableSize(table)));

    for (rmqt::FieldTable::const_iterator it = table.begin(); it != table.end();
         ++it) {
        encodeShortString(output, it->first);
        encodeFieldValue(output, it->second);
    }
}

void Types::encodeTimestamp(Writer& output, const bdlt::Datetime& timestamp)

{
    Types::write(output,
                 bdlb::BigEndianInt64::make(
                     bdlt::EpochUtil::convertToTimeT64(timestamp)));
}

bool Types::decodeTimestamp(bsl::optional<bdlt::Datetime>* timestamp,
                            rmqamqpt::Buffer* buffer)
{
    BSLS_ASSERT(timestamp);

    bdlt::EpochUtil::TimeT64 seconds = 0;
    if (!buffer->copy<bdlb::BigEndianInt64>(&seconds)) {
        BALL_LOG_ERROR << "Not enough data to read timestamp, available: "
                       << buffer->available();
        return false;
    }

    bdlt::Datetime value;
    const bool representable =
        0 == bdlt::EpochUtil::convertFromTimeT64(&value, seconds);

    BSLS_REVIEW_OPT(representable &&
                    "AMQP timestamp outside the bdlt::Datetime range");

    if (!representable) {
        BALL_LOG_ERROR << "Timestamp not representable as a datetime, "
                          "decoding as unset: "
                       << seconds;
        timestamp->reset();
        return true;
    }

    *timestamp = value;

    return true;
}

} // namespace rmqamqpt
} // namespace BloombergLP
