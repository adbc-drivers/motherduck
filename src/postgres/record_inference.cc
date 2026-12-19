// Copyright (c) 2026 ADBC Drivers Contributors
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

#include "record_inference.h"

#include <string>
#include <utility>

namespace adbcpq {

namespace {

// A bounds-checked cursor over one binary value.
class Cursor {
 public:
  Cursor(const uint8_t* data, int64_t size) : data_(data), size_(size) {}

  bool ReadInt32(int32_t* out) {
    if (size_ < 4) return false;
    const uint32_t value = (static_cast<uint32_t>(data_[0]) << 24) |
                           (static_cast<uint32_t>(data_[1]) << 16) |
                           (static_cast<uint32_t>(data_[2]) << 8) |
                           static_cast<uint32_t>(data_[3]);
    *out = static_cast<int32_t>(value);
    data_ += 4;
    size_ -= 4;
    return true;
  }

  bool ReadUInt32(uint32_t* out) {
    int32_t value;
    if (!ReadInt32(&value)) return false;
    *out = static_cast<uint32_t>(value);
    return true;
  }

  // Take the next len bytes as a value of their own. len < 0 is NULL and takes
  // nothing.
  bool Take(int32_t len, Cursor* out) {
    if (len < 0) {
      *out = Cursor(nullptr, -1);
      return true;
    }
    if (len > size_) return false;
    *out = Cursor(data_, len);
    data_ += len;
    size_ -= len;
    return true;
  }

  bool is_null() const { return size_ < 0; }
  bool empty() const { return size_ == 0; }

 private:
  const uint8_t* data_;
  int64_t size_;
};

}  // namespace

struct AnonymousRecordInference::Node {
  enum class Kind { kScalar, kRecord, kRecordArray };

  uint32_t oid = 0;
  Kind kind = Kind::kScalar;
  // For a record: whether a non-NULL value has shown its fields
  bool known = false;
  // For a record, its fields. For an array of records, the one element type.
  std::vector<Node> children;

  explicit Node(uint32_t type_oid) : oid(type_oid) {
    if (oid == kAnonymousRecordOid) {
      kind = Kind::kRecord;
    } else if (oid == kAnonymousRecordArrayOid) {
      kind = Kind::kRecordArray;
      children.emplace_back(kAnonymousRecordOid);
    }
  }

  // Learn from one non-NULL value. Returns false when the value is malformed or
  // disagrees with an earlier one.
  bool Observe(Cursor value) {
    switch (kind) {
      case Kind::kScalar:
        return true;
      case Kind::kRecord:
        return ObserveRecord(value);
      case Kind::kRecordArray:
        return ObserveArray(value);
    }
    return false;
  }

  // The record format: int32 field count, then per field its OID, an int32
  // length (-1 for NULL) and that many bytes.
  bool ObserveRecord(Cursor value) {
    int32_t n_fields;
    if (!value.ReadInt32(&n_fields) || n_fields < 0) return false;
    if (known && static_cast<size_t>(n_fields) != children.size()) return false;

    for (int32_t i = 0; i < n_fields; i++) {
      uint32_t field_oid;
      int32_t len;
      Cursor field(nullptr, -1);
      if (!value.ReadUInt32(&field_oid) || !value.ReadInt32(&len) ||
          !value.Take(len, &field)) {
        return false;
      }
      if (!known) {
        children.emplace_back(field_oid);
      } else if (children[i].oid != field_oid) {
        return false;
      }
      if (!field.is_null() && !children[i].Observe(field)) return false;
    }
    known = true;
    return value.empty();
  }

  // The array format: int32 dimension count, int32 flags, element OID, then per
  // dimension its size and lower bound, then each element as a length and bytes.
  bool ObserveArray(Cursor value) {
    int32_t n_dim;
    int32_t flags;
    uint32_t element_oid;
    if (!value.ReadInt32(&n_dim) || !value.ReadInt32(&flags) ||
        !value.ReadUInt32(&element_oid) || n_dim < 0) {
      return false;
    }
    if (element_oid != kAnonymousRecordOid) return false;

    int64_t n_items = n_dim == 0 ? 0 : 1;
    for (int32_t i = 0; i < n_dim; i++) {
      int32_t size;
      int32_t lower_bound;
      // The array reader accepts only lower bounds of 0 and 1, so keep any
      // other array opaque rather than fail the read.
      if (!value.ReadInt32(&size) || !value.ReadInt32(&lower_bound) || size < 0 ||
          (lower_bound != 0 && lower_bound != 1)) {
        return false;
      }
      n_items *= size;
      // Each element takes at least its 4-byte length, so a count larger than
      // any value could hold is malformed.
      if (n_items > INT32_MAX) return false;
    }

    for (int64_t i = 0; i < n_items; i++) {
      int32_t len;
      Cursor element(nullptr, -1);
      if (!value.ReadInt32(&len) || !value.Take(len, &element)) return false;
      if (!element.is_null() && !children[0].Observe(element)) return false;
    }
    return value.empty();
  }

  bool Complete() const {
    switch (kind) {
      case Kind::kScalar:
        return true;
      case Kind::kRecord:
        if (!known) return false;
        for (const Node& child : children) {
          if (!child.Complete()) return false;
        }
        return true;
      case Kind::kRecordArray:
        return children[0].Complete();
    }
    return false;
  }

  PostgresType Resolve(PostgresTypeResolver& resolver) const {
    switch (kind) {
      case Kind::kScalar: {
        PostgresType out;
        resolver.FindWithDefault(oid, &out);
        return out;
      }
      case Kind::kRecord: {
        if (!known) return PostgresType::Unnamed(oid);
        PostgresType out =
            PostgresType(PostgresTypeId::kRecord).WithPgTypeInfo(oid, "record");
        for (size_t i = 0; i < children.size(); i++) {
          out.AppendChild("f" + std::to_string(i + 1), children[i].Resolve(resolver));
        }
        return out;
      }
      case Kind::kRecordArray:
        // An array that never held a record says nothing about its elements.
        if (!children[0].known) return PostgresType::Unnamed(oid);
        return children[0].Resolve(resolver).Array(oid, "_record");
    }
    return PostgresType::Unnamed(oid);
  }
};

bool AnonymousRecordInference::Applies(uint32_t oid) {
  return oid == kAnonymousRecordOid || oid == kAnonymousRecordArrayOid;
}

AnonymousRecordInference::AnonymousRecordInference(uint32_t oid)
    : root_(std::make_unique<Node>(oid)) {}

AnonymousRecordInference::~AnonymousRecordInference() = default;
AnonymousRecordInference::AnonymousRecordInference(AnonymousRecordInference&&) noexcept =
    default;
AnonymousRecordInference& AnonymousRecordInference::operator=(
    AnonymousRecordInference&&) noexcept = default;

void AnonymousRecordInference::Observe(const uint8_t* data, int32_t len) {
  if (inconsistent_ || len < 0) return;
  if (!root_->Observe(Cursor(data, len))) inconsistent_ = true;
}

bool AnonymousRecordInference::Complete() const {
  return inconsistent_ || root_->Complete();
}

PostgresType AnonymousRecordInference::Resolve(PostgresTypeResolver& resolver) const {
  if (inconsistent_) return PostgresType::Unnamed(root_->oid);
  return root_->Resolve(resolver);
}

}  // namespace adbcpq
