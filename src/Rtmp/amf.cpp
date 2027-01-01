/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <string.h>
#include <stdexcept>
#include "amf.h"
#include "utils.h"
#include "Util/util.h"
#include "Util/logger.h"
#include "Network/sockutil.h"
#include "Network/Buffer.h"
#ifdef ENABLE_RUST_PARSER
#include "zlm_ffi.h"
#endif

using namespace std;
using namespace toolkit;

/////////////////////AMFValue/////////////////////////////
inline void AMFValue::destroy() {
    switch (_type) {
    case AMF_STRING:
        if (_value.string) {
            delete _value.string;
            _value.string = nullptr;
        }
        break;
    case AMF_OBJECT:
    case AMF_ECMA_ARRAY:
        if (_value.object) {
            delete _value.object;
            _value.object = nullptr;
        }
        break;
    case AMF_STRICT_ARRAY:
        if (_value.array) {
            delete _value.array;
            _value.array = nullptr;
        }
        break;
    default:
        break;
    }
}

inline void AMFValue::init() {
    switch (_type) {
#ifdef ENABLE_RUST_PARSER
    case AMF_DATE:
        _value.number = 0;
        break;
    case AMF_REFERENCE:
        _value.integer = 0;
        break;
#endif
    case AMF_OBJECT:
    case AMF_ECMA_ARRAY:
        _value.object = new mapType;
        break;
    case AMF_STRING:
        _value.string = new std::string;
        break;
    case AMF_STRICT_ARRAY:
        _value.array = new arrayType;
        break;

    default:
        break;
    }
}

AMFValue::AMFValue(AMFType type) :
        _type(type) {
    init();
}

AMFValue::~AMFValue() {
    destroy();
}

AMFValue::AMFValue(const char *s) :
        _type(AMF_STRING) {
    init();
    *_value.string = s;
}

AMFValue::AMFValue(const std::string &s) :
        _type(AMF_STRING) {
    init();
    *_value.string = s;
}

AMFValue::AMFValue(double n) :
        _type(AMF_NUMBER) {
    init();
    _value.number = n;
}

AMFValue::AMFValue(int i) :
        _type(AMF_INTEGER) {
    init();
    _value.integer = i;
}

AMFValue::AMFValue(bool b) :
        _type(AMF_BOOLEAN) {
    init();
    _value.boolean = b;
}

AMFValue::AMFValue(const AMFValue &from) :
        _type(AMF_NULL) {
    *this = from;
}

AMFValue& AMFValue::operator = (const AMFValue &from) {
    destroy();
    _type = from._type;
#ifdef ENABLE_RUST_PARSER
    _date_timezone = from._date_timezone;
    _wire_string = from._wire_string;
    _amf3 = from._amf3;
    _source_index = from._source_index;
    _field_index = from._field_index;
#endif
    init();
    switch (_type) {
    case AMF_STRING:
        *_value.string = (*from._value.string);
        break;
    case AMF_OBJECT:
    case AMF_ECMA_ARRAY:
        *_value.object = (*from._value.object);
        break;
    case AMF_STRICT_ARRAY:
        *_value.array = (*from._value.array);
        break;
#ifdef ENABLE_RUST_PARSER
    case AMF_DATE:
#endif
    case AMF_NUMBER:
        _value.number = from._value.number;
        break;
#ifdef ENABLE_RUST_PARSER
    case AMF_REFERENCE:
#endif
    case AMF_INTEGER:
        _value.integer = from._value.integer;
        break;
    case AMF_BOOLEAN:
        _value.boolean = from._value.boolean;
        break;
    default:
        break;
    }
    return *this;
}

void AMFValue::clear() {
    switch (_type) {
        case AMF_STRING:
            _value.string->clear();
            break;
        case AMF_OBJECT:
        case AMF_ECMA_ARRAY:
            _value.object->clear();
            break;
        default:
            break;
    }
}

AMFType AMFValue::type() const {
    return _type;
}

const std::string &AMFValue::as_string() const {
    if(_type != AMF_STRING){
        throw std::runtime_error("AMF not a string");
    }
    return *_value.string;
}

double AMFValue::as_number() const {
    switch (_type) {
#ifdef ENABLE_RUST_PARSER
        case AMF_DATE:
#endif
        case AMF_NUMBER:
            return _value.number;
        case AMF_INTEGER:
            return _value.integer;
        case AMF_BOOLEAN:
            return _value.boolean;
        default:
            throw std::runtime_error("AMF not a number");
    }
}

int AMFValue::as_integer() const {
    switch (_type) {
        case AMF_NUMBER:
            return (int)_value.number;
#ifdef ENABLE_RUST_PARSER
        case AMF_REFERENCE:
#endif
        case AMF_INTEGER:
            return _value.integer;
        case AMF_BOOLEAN:
            return _value.boolean;
        default:
            throw std::runtime_error("AMF not a integer");
    }
}

bool AMFValue::as_boolean() const {
    switch (_type) {
        case AMF_NUMBER:
            return _value.number;
        case AMF_INTEGER:
            return _value.integer;
        case AMF_BOOLEAN:
            return _value.boolean;
        default:
            throw std::runtime_error("AMF not a boolean");
    }
}

string AMFValue::to_string() const{
    switch (_type) {
#ifdef ENABLE_RUST_PARSER
        case AMF_DATE:
            return StrPrinter << _value.number;
        case AMF_REFERENCE:
            return StrPrinter << _value.integer;
#endif
        case AMF_NUMBER:
            return StrPrinter << _value.number;
        case AMF_INTEGER:
            return StrPrinter << _value.integer;
        case AMF_BOOLEAN:
            return _value.boolean ? "true" : "false";
        case AMF_STRING:
            return *(_value.string);
        case AMF_OBJECT:
            return "object";
        case AMF_NULL:
            return "null";
        case AMF_UNDEFINED:
            return "undefined";
        case AMF_ECMA_ARRAY:
            return "ecma_array";
        case AMF_STRICT_ARRAY:
            return "strict_array";
        default:
            throw std::runtime_error("can not convert to string ");
    }
}

const AMFValue& AMFValue::operator[](const char *str) const {
    if (_type != AMF_OBJECT && _type != AMF_ECMA_ARRAY) {
        throw std::runtime_error("AMF not a object");
    }
    auto i = _value.object->find(str);
    if (i == _value.object->end()) {
        static AMFValue val(AMF_NULL);
        return val;
    }
    return i->second;
}

void AMFValue::object_for_each(const function<void(const string &key, const AMFValue &val)> &fun) const {
    if (_type != AMF_OBJECT && _type != AMF_ECMA_ARRAY) {
        throw std::runtime_error("AMF not a object");
    }
    for (auto & pr : *(_value.object)) {
        fun(pr.first, pr.second);
    }
}

AMFValue::operator bool() const{
    return _type != AMF_NULL;
}
void AMFValue::set(const std::string &s, const AMFValue &val) {
    if (_type != AMF_OBJECT && _type != AMF_ECMA_ARRAY) {
        throw std::runtime_error("AMF not a object");
    }
#ifdef ENABLE_RUST_PARSER
    auto inserted = _value.object->emplace(s, val);
    if (inserted.second) {
        inserted.first->second._field_index = _value.object->size() - 1;
    }
#else
    _value.object->emplace(s, val);
#endif
}
void AMFValue::add(const AMFValue &val) {
    if (_type != AMF_STRICT_ARRAY) {
        throw std::runtime_error("AMF not a array");
    }
    assert(_type == AMF_STRICT_ARRAY);
    _value.array->push_back(val);
}

const AMFValue::mapType &AMFValue::getMap() const {
    if (_type != AMF_OBJECT && _type != AMF_ECMA_ARRAY) {
        throw std::runtime_error("AMF not a object");
    }
    return *_value.object;
}
const AMFValue::arrayType &AMFValue::getArr() const {
    if (_type != AMF_STRICT_ARRAY) {
        throw std::runtime_error("AMF not a array");
    }
    return *_value.array;
}
///////////////////////////////////////////////////////////////////////////

enum {
    AMF0_NUMBER,
    AMF0_BOOLEAN,
    AMF0_STRING,
    AMF0_OBJECT,
    AMF0_MOVIECLIP,
    AMF0_NULL,
    AMF0_UNDEFINED,
    AMF0_REFERENCE,
    AMF0_ECMA_ARRAY,
    AMF0_OBJECT_END,
    AMF0_STRICT_ARRAY,
    AMF0_DATE,
    AMF0_LONG_STRING,
    AMF0_UNSUPPORTED,
    AMF0_RECORD_SET,
    AMF0_XML_OBJECT,
    AMF0_TYPED_OBJECT,
    AMF0_SWITCH_AMF3,
};

enum {
    AMF3_UNDEFINED,
    AMF3_NULL,
    AMF3_FALSE,
    AMF3_TRUE,
    AMF3_INTEGER,
    AMF3_NUMBER,
    AMF3_STRING,
    AMF3_LEGACY_XML,
    AMF3_DATE,
    AMF3_ARRAY,
    AMF3_OBJECT,
    AMF3_XML,
    AMF3_BYTE_ARRAY,
};

////////////////////////////////Encoder//////////////////////////////////////////
#ifdef ENABLE_RUST_PARSER
void AMFEncoder::write_prefix(uint8_t marker, size_t value, double number, int16_t timezone) {
    uint8_t prefix[11]; // Date is the longest fixed-size field.
    auto len = zlm_amf0_encode_prefix(marker, value, number, timezone, prefix, sizeof(prefix));
    if (len < 0) {
        throw std::runtime_error("Invalid AMF field length");
    }
    buf.append(reinterpret_cast<const char *>(prefix), len);
}

AMFEncoder & AMFEncoder::operator <<(const char *s) {
    if (!s) {
        return *this << nullptr;
    }
    auto len = strlen(s);
    write_prefix(len <= 0xffff ? AMF0_STRING : AMF0_LONG_STRING, len);
    buf.append(s, len);
    return *this;
}

AMFEncoder & AMFEncoder::operator <<(const std::string &s) {
    if (s.empty()) {
        return *this << nullptr;
    }
    write_prefix(s.size() <= 0xffff ? AMF0_STRING : AMF0_LONG_STRING, s.size());
    buf += s;
    return *this;
}

AMFEncoder & AMFEncoder::operator <<(std::nullptr_t) {
    write_prefix(AMF0_NULL);
    return *this;
}

AMFEncoder & AMFEncoder::write_undefined() {
    write_prefix(AMF0_UNDEFINED);
    return *this;
}
#else
AMFEncoder & AMFEncoder::operator <<(const char *s) {
    if (s) {
        buf += char(AMF0_STRING);
        auto len = strlen(s);
        assert(len <= 0xFFFF);
        uint16_t str_len = htons((uint16_t)len);
        buf.append((char *) &str_len, 2);
        buf += s;
    } else {
        buf += char(AMF0_NULL);
    }
    return *this;
}

AMFEncoder & AMFEncoder::operator <<(const std::string &s) {
    if (!s.empty()) {
        buf += char(AMF0_STRING);
        assert(s.size() <= 0xFFFF);
        uint16_t str_len = htons((uint16_t)s.size());
        buf.append((char *) &str_len, 2);
        buf += s;
    } else {
        buf += char(AMF0_NULL);
    }
    return *this;
}

AMFEncoder & AMFEncoder::operator <<(std::nullptr_t) {
    buf += char(AMF0_NULL);
    return *this;
}

AMFEncoder & AMFEncoder::write_undefined() {
    buf += char(AMF0_UNDEFINED);
    return *this;

}
#endif

AMFEncoder & AMFEncoder::operator <<(const int n){
    return (*this) << (double)n;
}

AMFEncoder & AMFEncoder::operator <<(const double n) {
#ifdef ENABLE_RUST_PARSER
    write_prefix(AMF0_NUMBER, 0, n);
#else
    buf += char(AMF0_NUMBER);
    uint64_t encoded = 0;
    memcpy(&encoded, &n, 8);
    uint32_t val = htonl(encoded >> 32);
    buf.append((char *) &val, 4);
    val = htonl(encoded & 0xFFFFFFFF);
    buf.append((char *) &val, 4);
#endif
    return *this;
}

AMFEncoder & AMFEncoder::operator <<(const bool b) {
#ifdef ENABLE_RUST_PARSER
    write_prefix(AMF0_BOOLEAN, b);
#else
    buf += char(AMF0_BOOLEAN);
    buf += char(b);
#endif
    return *this;
}

AMFEncoder & AMFEncoder::operator <<(const AMFValue& value) {
#ifdef ENABLE_RUST_PARSER
    // AMF0 and AMF3 have separate source tables, but share one AMF0 output table.
    auto type = value.type();
    if (type == AMF_OBJECT || type == AMF_ECMA_ARRAY || type == AMF_STRICT_ARRAY || type == AMF_DATE) {
        if (value._source_index != SIZE_MAX) {
            _ref_indices[{value._amf3, value._source_index}] = _object_count;
        }
        ++_object_count;
    }
#endif
    switch ((int) value.type()) {
#ifdef ENABLE_RUST_PARSER
    case AMF_DATE:
        write_prefix(AMF0_DATE, 0, value.as_number(), value._date_timezone);
        break;
    case AMF_REFERENCE: {
        auto index = value.as_integer();
        auto it = _ref_indices.find({value._amf3, index});
        write_prefix(AMF0_REFERENCE, it == _ref_indices.end() ? index : it->second);
        break;
    }
#endif
    case AMF_STRING:
#ifdef ENABLE_RUST_PARSER
        if (value._wire_string) {
            write_prefix(value._wire_string, value.as_string().size());
            buf += value.as_string();
            break;
        }
#endif
        *this << value.as_string();
        break;
    case AMF_NUMBER:
        *this << value.as_number();
        break;
    case AMF_INTEGER:
        *this << value.as_integer();
        break;
    case AMF_BOOLEAN:
        *this << value.as_boolean();
        break;
#ifdef ENABLE_RUST_PARSER
    case AMF_OBJECT:
    case AMF_ECMA_ARRAY: {
        auto &items = value.getMap();
        write_prefix(value.type() == AMF_OBJECT ? AMF0_OBJECT : AMF0_ECMA_ARRAY, items.size());
        // A reference may target an earlier field whose key sorts after it.
        std::vector<const AMFValue::mapType::value_type *> fields(items.size());
        for (auto &pr : items) {
            fields[pr.second._field_index] = &pr;
        }
        for (auto field : fields) {
            write_key(field->first);
            *this << field->second;
        }
        write_prefix(AMF0_OBJECT_END);
        break;
    }
#else
    case AMF_OBJECT: {
        buf += char(AMF0_OBJECT);
        for (auto &pr : value.getMap()) {
            write_key(pr.first);
            *this << pr.second;
        }
        write_key("");
        buf += char(AMF0_OBJECT_END);
    }
        break;
    case AMF_ECMA_ARRAY: {
        buf += char(AMF0_ECMA_ARRAY);
        uint32_t sz = htonl((uint32_t)value.getMap().size());
        buf.append((char *) &sz, 4);
        for (auto &pr : value.getMap()) {
            write_key(pr.first);
            *this << pr.second;
        }
        write_key("");
        buf += char(AMF0_OBJECT_END);
    }
        break;
#endif
    case AMF_NULL:
        *this << nullptr;
        break;
    case AMF_UNDEFINED:
        this->write_undefined();
        break;
    case AMF_STRICT_ARRAY: {
#ifdef ENABLE_RUST_PARSER
        write_prefix(AMF0_STRICT_ARRAY, value.getArr().size());
#else
        buf += char(AMF0_STRICT_ARRAY);
        uint32_t sz = htonl((uint32_t)value.getArr().size());
        buf.append((char *) &sz, 4);
#endif
        for (auto &val : value.getArr()) {
            *this << val;
        }
        //write_key("");
        //buf += char(AMF0_OBJECT_END);
    }
        break;
    }
    return *this;

}

void AMFEncoder::write_key(const std::string& s) {
#ifdef ENABLE_RUST_PARSER
    // Keys use the two-byte short-string length without the string marker.
    uint8_t prefix[3];
    if (zlm_amf0_encode_prefix(AMF0_STRING, s.size(), 0, 0, prefix, sizeof(prefix)) < 0) {
        throw std::runtime_error("Invalid AMF key length");
    }
    buf.append(reinterpret_cast<const char *>(prefix + 1), 2);
#else
    assert(s.size() <= 0xFFFF);
    uint16_t str_len = htons((uint16_t)s.size());
    buf.append((char *) &str_len, 2);
#endif
    buf += s;
}

void AMFEncoder::clear() {
    buf.clear();
#ifdef ENABLE_RUST_PARSER
    _ref_indices.clear();
    _object_count = 0;
#endif
}

const std::string& AMFEncoder::data() const {
    return buf;
}

//////////////////Decoder//////////////////

AMFDecoder::DepthGuard::DepthGuard(AMFDecoder &decoder) : _decoder(decoder) {
    if (_decoder.depth >= AMFDecoder::kMaxDepth) {
        throw std::runtime_error("Maximum AMF nesting depth exceeded");
    }
    ++_decoder.depth;
}

AMFDecoder::DepthGuard::~DepthGuard() {
    --_decoder.depth;
}

size_t AMFDecoder::remain() const {
    return pos < buf.size() ? buf.size() - pos : 0;
}

uint8_t AMFDecoder::front() {
    if (pos >= buf.size()) {
        throw std::runtime_error("Not enough data");
    }
    return uint8_t(buf[pos]);
}

uint8_t AMFDecoder::pop_front() {
    if (version == 0 && front() == AMF0_SWITCH_AMF3) {
        InfoL << "entering AMF3 mode";
        pos++;
        version = 3;
    }

    if (pos >= buf.size()) {
        throw std::runtime_error("Not enough data");
    }
    return uint8_t(buf[pos++]);
}

#ifdef ENABLE_RUST_PARSER
ZlmAmfField AMFDecoder::read_field(uint8_t marker, uint8_t field_version) {
    if (!remain()) {
        throw std::runtime_error("Not enough data");
    }
    ZlmAmfField field{};
    auto status = zlm_amf_read_field(reinterpret_cast<const uint8_t *>(buf.data() + pos), remain(), field_version, marker, &field);
    pos += field.consumed;
    if (status != 0) {
        throw std::runtime_error(status == ZLM_ERR_TOO_SHORT ? "Not enough data" : "Unsupported AMF field");
    }
    return field;
}

std::string AMFDecoder::read_amf3_string() {
    auto header = read_field(AMF3_STRING, 3).value;
    auto length_or_index = header >> 1;
    if (!(header & 1)) {
        if (length_or_index >= _string_refs.size()) {
            throw std::runtime_error("Invalid AMF3 string reference");
        }
        auto &ref = _string_refs[length_or_index];
        return buf.substr(ref.first, ref.second);
    }
    if (length_or_index) {
        _string_refs.emplace_back(pos - length_or_index, length_or_index);
    }
    return buf.substr(pos - length_or_index, length_or_index);
}
#endif

template<>
double AMFDecoder::load<double>() {
#ifdef ENABLE_RUST_PARSER
    auto marker = pop_front();
    if (version == 3 && (marker == AMF3_NUMBER || marker == AMF3_INTEGER)) {
        return read_field(marker, 3).number;
    }
    if (marker != AMF0_NUMBER) {
        throw std::runtime_error("Expected a number");
    }
    return read_field(marker).number;
#else
    if (pop_front() != AMF0_NUMBER) {
        throw std::runtime_error("Expected a number");
    }
    if (pos + 8 > buf.size()) {
        throw std::runtime_error("Not enough data");
    }
    uint64_t val = ((uint64_t) load_be32(&buf[pos]) << 32) | load_be32(&buf[pos + 4]);
    double n = 0;
    static_assert(sizeof(n) == sizeof(val), "sizeof(double) not eq sizeof(uint64_t)");
    memcpy(&n, &val, sizeof(n));
    pos += 8;
    return n;
#endif

}

template<>
bool AMFDecoder::load<bool>() {
#ifdef ENABLE_RUST_PARSER
    auto marker = pop_front();
    if (version == 3 && (marker == AMF3_FALSE || marker == AMF3_TRUE)) {
        return marker == AMF3_TRUE;
    }
    if (marker != AMF0_BOOLEAN) {
        throw std::runtime_error("Expected a boolean");
    }
    return read_field(marker).value != 0;
#else
    if (pop_front() != AMF0_BOOLEAN) {
        throw std::runtime_error("Expected a boolean");
    }
    return pop_front() != 0;
#endif
}
template<>
unsigned int AMFDecoder::load<unsigned int>() {
#ifdef ENABLE_RUST_PARSER
    return read_field(AMF3_INTEGER, 3).value;
#else
    unsigned int value = 0;
    for (int i = 0; i < 4; ++i) {
        uint8_t b = pop_front();
        if (i == 3) {
            /* use all bits from 4th byte */
            value = (value << 8) | b;
            break;
        }
        value = (value << 7) | (b & 0x7f);
        if ((b & 0x80) == 0)
            break;
    }
    return value;
#endif
}

template<>
int AMFDecoder::load<int>() {
    if (version == 3) {
#ifdef ENABLE_RUST_PARSER
        return (int)load<double>();
#else
        return (int)load<unsigned int>();
#endif
    } else {
        return (int)load<double>();
    }
}

template<>
std::string AMFDecoder::load<std::string>() {
#ifdef ENABLE_RUST_PARSER
    auto type = pop_front();
    if (version == 3) {
        if (type != AMF3_STRING) {
            throw std::runtime_error("Expected a string");
        }
        return read_amf3_string();
    }
    if (type != AMF0_STRING && type != AMF0_LONG_STRING) {
        throw std::runtime_error("Expected a string");
    }
    auto len = read_field(type).value;
    return buf.substr(pos - len, len);
#else
    size_t str_len = 0;
    uint8_t type = pop_front();
    if (version == 3) {
        if (type != AMF3_STRING) {
            throw std::runtime_error("Expected a string");
        }
        str_len = load<unsigned int>() / 2;

    } else {
        if (type != AMF0_STRING) {
            throw std::runtime_error("Expected a string");
        }
        if (pos + 2 > buf.size()) {
            throw std::runtime_error("Not enough data");
        }
        str_len = load_be16(&buf[pos]);
        pos += 2;
    }
    if (pos + str_len > buf.size()) {
        throw std::runtime_error("Not enough data");
    }
    std::string s = buf.substr(pos, str_len);
    pos += str_len;
    return s;
#endif
}

#ifdef ENABLE_RUST_PARSER
AMFValue AMFDecoder::load_amf3() {
    auto marker = front();
    switch (marker) {
    case AMF3_STRING:
        ++pos;
        return read_amf3_string();
    case AMF3_NUMBER:
        ++pos;
        return read_field(marker, 3).number;
    case AMF3_INTEGER:
        ++pos;
        return (int)read_field(marker, 3).number;
    case AMF3_FALSE:
    case AMF3_TRUE:
        ++pos;
        return marker == AMF3_TRUE;
    case AMF3_NULL:
    case AMF3_UNDEFINED:
        ++pos;
        return marker == AMF3_NULL ? AMF_NULL : AMF_UNDEFINED;
    case AMF3_ARRAY: {
        ++pos;
        auto header = read_field(marker, 3).value;
        auto count = header >> 1;
        if (!(header & 1)) {
            if (count >= _array_count) {
                throw std::runtime_error("Invalid AMF3 array reference");
            }
            AMFValue ref(AMF_REFERENCE);
            ref._amf3 = true;
            ref._value.integer = count;
            return ref;
        }
        DepthGuard depth_guard(*this);
        auto key = read_amf3_string();
        const bool dense = key.empty();
        AMFValue array(dense ? AMF_STRICT_ARRAY : AMF_ECMA_ARRAY);
        array._amf3 = true;
        array._source_index = _array_count++;
        while (!key.empty()) {
            array.set(key, load_amf3());
            key = read_amf3_string();
        }
        if (count > remain()) {
            throw std::runtime_error("Not enough data");
        }
        for (uint32_t i = 0; i < count; ++i) {
            if (dense) {
                array.add(load_amf3());
            } else {
                // The AMFValue map also represents the indexed part of mixed arrays.
                array.set(std::to_string(i), load_amf3());
            }
        }
        return array;
    }
    default:
        throw std::runtime_error(StrPrinter << "Unsupported AMF3 type:" << (int)marker << endl);
    }
}
#endif

template<>
AMFValue AMFDecoder::load<AMFValue>() {
    uint8_t type = front();
    if (version == 3) {
#ifdef ENABLE_RUST_PARSER
        return load_amf3();
#else
        switch (type) {
        case AMF3_STRING:
            return load<std::string>();
        case AMF3_NUMBER:
            return load<double>();
        case AMF3_INTEGER:
            return load<int>();
        case AMF3_FALSE:
            pos++;
            return false;
        case AMF3_TRUE:
            pos++;
            return true;
        case AMF3_OBJECT:
            return load_object();
        case AMF3_ARRAY:
            return load_ecma();
        case AMF3_NULL:
            pos++;
            return AMF_NULL;
        case AMF3_UNDEFINED:
            pos++;
            return AMF_UNDEFINED;
        default:
            throw std::runtime_error(
            StrPrinter << "Unsupported AMF3 type:" << (int) type << endl);
        }
#endif
    } else {
        switch (type) {
#ifdef ENABLE_RUST_PARSER
        case AMF0_SWITCH_AMF3:
            ++pos;
            return load_amf3();
        case AMF0_REFERENCE: {
            ++pos;
            AMFValue ref(AMF_REFERENCE);
            ref._value.integer = read_field(type).value;
            return ref;
        }
        case AMF0_DATE: {
            ++pos;
            auto date = read_field(type);
            AMFValue value(AMF_DATE);
            value._source_index = _object_count++;
            value._value.number = date.number;
            value._date_timezone = date.timezone;
            return value;
        }
        case AMF0_LONG_STRING:
        case AMF0_STRING: {
            AMFValue value(load<std::string>());
            value._wire_string = type;
            return value;
        }
#else
        case AMF0_STRING:
            return load<std::string>();
#endif
        case AMF0_NUMBER:
            return load<double>();
        case AMF0_BOOLEAN:
            return load<bool>();
        case AMF0_OBJECT:
            return load_object();
        case AMF0_ECMA_ARRAY:
            return load_ecma();
        case AMF0_NULL:
            pos++;
            return AMF_NULL;
        case AMF0_UNDEFINED:
            pos++;
            return AMF_UNDEFINED;
        case AMF0_STRICT_ARRAY:
            return load_arr();
        default:
            throw std::runtime_error(
            StrPrinter << "Unsupported AMF type:" << (int) type << endl);
        }
    }

}

std::string AMFDecoder::load_key() {
#ifdef ENABLE_RUST_PARSER
    auto len = read_field(AMF0_STRING).value;
    return buf.substr(pos - len, len);
#else
    if (pos + 2 > buf.size()) {
        throw std::runtime_error("Not enough data");
    }
    size_t str_len = load_be16(&buf[pos]);
    pos += 2;
    if (pos + str_len > buf.size()) {
        throw std::runtime_error("Not enough data");
    }
    std::string s = buf.substr(pos, str_len);
    pos += str_len;
    return s;
#endif

}

AMFValue AMFDecoder::load_object() {
    DepthGuard depth_guard(*this);
    AMFValue object(AMF_OBJECT);
#ifdef ENABLE_RUST_PARSER
    object._source_index = _object_count++;
#endif
    if (pop_front() != AMF0_OBJECT) {
        throw std::runtime_error("Expected an object");
    }
    while (1) {
        std::string key = load_key();
        if (key.empty())
            break;
        AMFValue value = load<AMFValue>();
        object.set(key, value);
    }
    if (pop_front() != AMF0_OBJECT_END) {
        throw std::runtime_error("expected object end");
    }
    return object;
}

AMFValue AMFDecoder::load_ecma() {
    DepthGuard depth_guard(*this);
    /* ECMA array is the same as object, with 4 extra zero bytes */
    AMFValue object(AMF_ECMA_ARRAY);
    if (pop_front() != AMF0_ECMA_ARRAY) {
        throw std::runtime_error("Expected an ECMA array");
    }
#ifdef ENABLE_RUST_PARSER
    read_field(AMF0_ECMA_ARRAY);
    object._source_index = _object_count++;
#else
    if (pos + 4 > buf.size()) {
        throw std::runtime_error("Not enough data");
    }
    pos += 4;
#endif
    while (1) {
        std::string key = load_key();
        if (key.empty())
            break;
        AMFValue value = load<AMFValue>();
        object.set(key, value);
    }
    if (pop_front() != AMF0_OBJECT_END) {
        throw std::runtime_error("expected object end");
    }
    return object;
}
AMFValue AMFDecoder::load_arr() {
    DepthGuard depth_guard(*this);
    /* Strict array is a count-prefixed list of AMF values. */
    AMFValue object(AMF_STRICT_ARRAY);
    if (pop_front() != AMF0_STRICT_ARRAY) {
        throw std::runtime_error("Expected an STRICT array");
    }
#ifdef ENABLE_RUST_PARSER
    auto arrSize = read_field(AMF0_STRICT_ARRAY).value;
    object._source_index = _object_count++;
#else
    if (pos + 4 > buf.size()) {
        throw std::runtime_error("Not enough data");
    }
    int arrSize = load_be32(&buf[pos]);
    pos += 4;
#endif
    while (arrSize--) {
        AMFValue value = load<AMFValue>();
        object.add(value);
    }
    /*pos += 2;
    if (pop_front() != AMF0_OBJECT_END) {
        throw std::runtime_error("expected object end");
    }*/
    return object;
}

AMFDecoder::AMFDecoder(const BufferLikeString &buf_in, size_t pos_in, int version_in) :
        buf(buf_in), pos(pos_in), version(version_in) {
}

std::string amfLoadLeadingString(AMFDecoder &dec) {
    // Some non-standard publishers prepend two numbers to metadata. Only skip
    // that known, fixed-size anomaly: decoding arbitrary values here can turn a
    // compact strict array into a large AMFValue allocation before it is ignored.
    for (size_t i = 0; i < 2 && dec.remain() && dec.version == 0 && dec.front() == AMF0_NUMBER; ++i) {
        dec.load<double>();
    }
    return dec.remain() ? dec.load<std::string>() : "";
}
