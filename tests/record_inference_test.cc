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

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <nanoarrow/nanoarrow.hpp>

#include "copy/reader.h"
#include "postgres_type.h"
#include "record_inference.h"
#include "type_resolver_init.h"

namespace adbcpq {

namespace {

constexpr uint32_t kInt4Oid = 23;
constexpr uint32_t kTextOid = 25;

// One binary value, as the server sends it.
using Bytes = std::vector<uint8_t>;

void AppendInt32(Bytes* out, uint32_t value) {
  out->push_back(static_cast<uint8_t>(value >> 24));
  out->push_back(static_cast<uint8_t>(value >> 16));
  out->push_back(static_cast<uint8_t>(value >> 8));
  out->push_back(static_cast<uint8_t>(value));
}

void AppendValue(Bytes* out, const std::optional<Bytes>& value) {
  if (!value) {
    AppendInt32(out, static_cast<uint32_t>(-1));
    return;
  }
  AppendInt32(out, static_cast<uint32_t>(value->size()));
  out->insert(out->end(), value->begin(), value->end());
}

Bytes Int4(int32_t value) {
  Bytes out;
  AppendInt32(&out, static_cast<uint32_t>(value));
  return out;
}

Bytes Text(const std::string& value) { return Bytes(value.begin(), value.end()); }

struct Field {
  uint32_t oid;
  std::optional<Bytes> value;
};

Bytes Record(const std::vector<Field>& fields) {
  Bytes out;
  AppendInt32(&out, static_cast<uint32_t>(fields.size()));
  for (const Field& field : fields) {
    AppendInt32(&out, field.oid);
    AppendValue(&out, field.value);
  }
  return out;
}

// A one-dimensional array whose elements have element_oid.
Bytes Array(const std::vector<std::optional<Bytes>>& elements,
            uint32_t element_oid = kAnonymousRecordOid, int32_t lower_bound = 1) {
  Bytes out;
  AppendInt32(&out, 1);  // dimensions
  AppendInt32(&out, 0);  // flags
  AppendInt32(&out, element_oid);
  AppendInt32(&out, static_cast<uint32_t>(elements.size()));
  AppendInt32(&out, static_cast<uint32_t>(lower_bound));
  for (const auto& element : elements) AppendValue(&out, element);
  return out;
}

class RecordInferenceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(InternalAdbcInitializeTypeResolver(resolver).ok());
  }

  // Infer a type from values, as the result reader does. nullopt is NULL.
  PostgresType Infer(uint32_t oid, const std::vector<std::optional<Bytes>>& values,
                     bool* complete = nullptr) {
    AnonymousRecordInference inference(oid);
    for (const auto& value : values) {
      if (inference.Complete()) break;
      if (value) {
        inference.Observe(value->data(), static_cast<int32_t>(value->size()));
      } else {
        inference.Observe(nullptr, -1);
      }
    }
    if (complete != nullptr) *complete = inference.Complete();
    return inference.Resolve(resolver);
  }

  PostgresTypeResolver resolver;
};

std::string Format(const PostgresType& type) {
  nanoarrow::UniqueSchema schema;
  ArrowSchemaInit(schema.get());
  EXPECT_EQ(type.WithFieldName("col").SetSchema(schema.get()), NANOARROW_OK);
  char buf[1024];
  ArrowSchemaToString(schema.get(), buf, sizeof(buf), /*recursive=*/1);
  return buf;
}

}  // namespace

TEST_F(RecordInferenceTest, AppliesOnlyToAnonymousRecords) {
  EXPECT_TRUE(AnonymousRecordInference::Applies(kAnonymousRecordOid));
  EXPECT_TRUE(AnonymousRecordInference::Applies(kAnonymousRecordArrayOid));
  EXPECT_FALSE(AnonymousRecordInference::Applies(kInt4Oid));
  EXPECT_FALSE(AnonymousRecordInference::Applies(17001));
}

TEST_F(RecordInferenceTest, FieldsFromFirstValue) {
  bool complete = false;
  PostgresType type =
      Infer(kAnonymousRecordOid, {Record({{kInt4Oid, Int4(1)}, {kTextOid, Text("a")}})},
            &complete);
  EXPECT_TRUE(complete);
  ASSERT_EQ(type.type_id(), PostgresTypeId::kRecord);
  EXPECT_EQ(type.oid(), kAnonymousRecordOid);
  ASSERT_EQ(type.n_children(), 2);
  EXPECT_EQ(type.child(0).field_name(), "f1");
  EXPECT_EQ(type.child(0).type_id(), PostgresTypeId::kInt4);
  EXPECT_EQ(type.child(1).field_name(), "f2");
  EXPECT_EQ(type.child(1).type_id(), PostgresTypeId::kText);
  EXPECT_EQ(Format(type), "struct<f1: int32, f2: string>");
}

TEST_F(RecordInferenceTest, NullFieldValuesStillHaveTypes) {
  bool complete = false;
  PostgresType type =
      Infer(kAnonymousRecordOid,
            {Record({{kInt4Oid, std::nullopt}, {kTextOid, std::nullopt}})}, &complete);
  EXPECT_TRUE(complete);
  EXPECT_EQ(Format(type), "struct<f1: int32, f2: string>");
}

TEST_F(RecordInferenceTest, NullRecordsAreSkipped) {
  bool complete = false;
  PostgresType type =
      Infer(kAnonymousRecordOid,
            {std::nullopt, std::nullopt, Record({{kInt4Oid, Int4(1)}})}, &complete);
  EXPECT_TRUE(complete);
  EXPECT_EQ(Format(type), "struct<f1: int32>");
}

TEST_F(RecordInferenceTest, AllNullStaysOpaque) {
  bool complete = true;
  PostgresType type = Infer(kAnonymousRecordOid, {std::nullopt, std::nullopt}, &complete);
  EXPECT_FALSE(complete);
  EXPECT_EQ(type.type_id(), PostgresTypeId::kUnnamedArrowOpaque);
  EXPECT_EQ(type.oid(), kAnonymousRecordOid);
}

TEST_F(RecordInferenceTest, NoRowsStaysOpaque) {
  PostgresType type = Infer(kAnonymousRecordOid, {});
  EXPECT_EQ(type.type_id(), PostgresTypeId::kUnnamedArrowOpaque);
  EXPECT_EQ(Format(type), "arrow.opaque{binary}");
}

TEST_F(RecordInferenceTest, EmptyRecord) {
  bool complete = false;
  PostgresType type = Infer(kAnonymousRecordOid, {Record({})}, &complete);
  EXPECT_TRUE(complete);
  ASSERT_EQ(type.type_id(), PostgresTypeId::kRecord);
  EXPECT_EQ(type.n_children(), 0);
}

TEST_F(RecordInferenceTest, NestedRecord) {
  bool complete = false;
  Bytes inner = Record({{kInt4Oid, Int4(2)}, {kTextOid, Text("b")}});
  PostgresType type =
      Infer(kAnonymousRecordOid,
            {Record({{kInt4Oid, Int4(1)}, {kAnonymousRecordOid, inner}})}, &complete);
  EXPECT_TRUE(complete);
  EXPECT_EQ(Format(type), "struct<f1: int32, f2: struct<f1: int32, f2: string>>");
}

TEST_F(RecordInferenceTest, NestedNullRecordFilledByLaterRow) {
  AnonymousRecordInference inference(kAnonymousRecordOid);
  Bytes first = Record({{kInt4Oid, Int4(1)}, {kAnonymousRecordOid, std::nullopt}});
  inference.Observe(first.data(), static_cast<int32_t>(first.size()));
  EXPECT_FALSE(inference.Complete());

  Bytes second = Record(
      {{kInt4Oid, Int4(2)}, {kAnonymousRecordOid, Record({{kTextOid, Text("x")}})}});
  inference.Observe(second.data(), static_cast<int32_t>(second.size()));
  EXPECT_TRUE(inference.Complete());
  EXPECT_EQ(Format(inference.Resolve(resolver)),
            "struct<f1: int32, f2: struct<f1: string>>");
}

TEST_F(RecordInferenceTest, NestedAlwaysNullRecordStaysOpaque) {
  bool complete = true;
  PostgresType type = Infer(
      kAnonymousRecordOid,
      {Record({{kInt4Oid, Int4(1)}, {kAnonymousRecordOid, std::nullopt}})}, &complete);
  EXPECT_FALSE(complete);
  ASSERT_EQ(type.n_children(), 2);
  EXPECT_EQ(type.child(0).type_id(), PostgresTypeId::kInt4);
  EXPECT_EQ(type.child(1).type_id(), PostgresTypeId::kUnnamedArrowOpaque);
  EXPECT_EQ(type.child(1).oid(), kAnonymousRecordOid);
  EXPECT_EQ(Format(type), "struct<f1: int32, f2: arrow.opaque{binary}>");
}

TEST_F(RecordInferenceTest, StopsOnceComplete) {
  // The second value disagrees, but the first one already showed every field.
  bool complete = false;
  PostgresType type =
      Infer(kAnonymousRecordOid,
            {Record({{kInt4Oid, Int4(1)}}), Record({{kTextOid, Text("a")}})}, &complete);
  EXPECT_TRUE(complete);
  EXPECT_EQ(Format(type), "struct<f1: int32>");
}

TEST_F(RecordInferenceTest, DifferentFieldCountsStayOpaque) {
  // The first value is incomplete, so the second is still read.
  bool complete = false;
  PostgresType type =
      Infer(kAnonymousRecordOid,
            {Record({{kInt4Oid, Int4(1)}, {kAnonymousRecordOid, std::nullopt}}),
             Record({{kInt4Oid, Int4(1)}})},
            &complete);
  EXPECT_TRUE(complete);
  EXPECT_EQ(type.type_id(), PostgresTypeId::kUnnamedArrowOpaque);
  EXPECT_EQ(type.oid(), kAnonymousRecordOid);
}

TEST_F(RecordInferenceTest, DifferentFieldTypesStayOpaque) {
  // The first value is incomplete, so the second is still read.
  PostgresType type =
      Infer(kAnonymousRecordOid,
            {Record({{kInt4Oid, Int4(1)}, {kAnonymousRecordOid, std::nullopt}}),
             Record({{kTextOid, Text("a")}, {kAnonymousRecordOid, Record({})}})});
  EXPECT_EQ(type.type_id(), PostgresTypeId::kUnnamedArrowOpaque);
}

TEST_F(RecordInferenceTest, MalformedValueStaysOpaque) {
  Bytes value = Record({{kInt4Oid, Int4(1)}});
  value.pop_back();
  PostgresType type = Infer(kAnonymousRecordOid, {value});
  EXPECT_EQ(type.type_id(), PostgresTypeId::kUnnamedArrowOpaque);

  Bytes trailing = Record({{kInt4Oid, Int4(1)}});
  trailing.push_back(0);
  type = Infer(kAnonymousRecordOid, {trailing});
  EXPECT_EQ(type.type_id(), PostgresTypeId::kUnnamedArrowOpaque);
}

TEST_F(RecordInferenceTest, ArrayOfRecords) {
  bool complete = false;
  PostgresType type =
      Infer(kAnonymousRecordArrayOid,
            {std::nullopt, Array({}),
             Array({std::nullopt, Record({{kInt4Oid, Int4(1)}, {kTextOid, Text("a")}})})},
            &complete);
  EXPECT_TRUE(complete);
  ASSERT_EQ(type.type_id(), PostgresTypeId::kArray);
  EXPECT_EQ(type.oid(), kAnonymousRecordArrayOid);
  EXPECT_EQ(Format(type), "list<item: struct<f1: int32, f2: string>>");
}

TEST_F(RecordInferenceTest, ArrayWithoutRecordsStaysOpaque) {
  bool complete = true;
  PostgresType type =
      Infer(kAnonymousRecordArrayOid, {Array({}), Array({std::nullopt})}, &complete);
  EXPECT_FALSE(complete);
  EXPECT_EQ(type.type_id(), PostgresTypeId::kUnnamedArrowOpaque);
  EXPECT_EQ(type.oid(), kAnonymousRecordArrayOid);
}

TEST_F(RecordInferenceTest, ArrayWithUnsupportedLowerBoundStaysOpaque) {
  // The array reader rejects lower bounds other than 0 and 1.
  PostgresType type = Infer(
      kAnonymousRecordArrayOid,
      {Array({Record({{kInt4Oid, Int4(1)}})}, kAnonymousRecordOid, /*lower_bound=*/5)});
  EXPECT_EQ(type.type_id(), PostgresTypeId::kUnnamedArrowOpaque);
  EXPECT_EQ(type.oid(), kAnonymousRecordArrayOid);

  type = Infer(kAnonymousRecordArrayOid,
               {Array({Record({{kInt4Oid, Int4(1)}})}, kAnonymousRecordOid,
                      /*lower_bound=*/0)});
  EXPECT_EQ(Format(type), "list<item: struct<f1: int32>>");
}

TEST_F(RecordInferenceTest, ArrayOfOtherElementsStaysOpaque) {
  PostgresType type = Infer(kAnonymousRecordArrayOid, {Array({Int4(1)}, kInt4Oid)});
  EXPECT_EQ(type.type_id(), PostgresTypeId::kUnnamedArrowOpaque);
}

TEST_F(RecordInferenceTest, RecordWithArrayOfRecords) {
  Bytes value =
      Record({{kAnonymousRecordArrayOid, Array({Record({{kTextOid, Text("a")}})})}});
  PostgresType type = Infer(kAnonymousRecordOid, {value});
  EXPECT_EQ(Format(type), "struct<f1: list<item: struct<f1: string>>>");
}

TEST_F(RecordInferenceTest, UnknownFieldTypeIsOpaque) {
  PostgresType type = Infer(kAnonymousRecordOid, {Record({{99999, Text("raw")}})});
  ASSERT_EQ(type.n_children(), 1);
  EXPECT_EQ(type.child(0).type_id(), PostgresTypeId::kUnnamedArrowOpaque);
  EXPECT_EQ(Format(type), "struct<f1: arrow.opaque{binary}>");
}

// Reads values into a column of type, as the result reader does.
class RecordReadTest : public RecordInferenceTest {
 protected:
  void Start(const PostgresType& type) {
    type_ = type.WithFieldName("col");
    ArrowSchemaInit(schema_.get());
    ASSERT_EQ(type_.SetSchema(schema_.get()), NANOARROW_OK);
    ASSERT_EQ(MakeCopyFieldReader(type_, schema_.get(), &reader_, &error_), NANOARROW_OK)
        << error_.message;
    reader_->Init(type_);
    ASSERT_EQ(reader_->InitSchema(schema_.get()), NANOARROW_OK);
    ASSERT_EQ(ArrowArrayInitFromSchema(array_.get(), schema_.get(), &error_),
              NANOARROW_OK);
    ASSERT_EQ(ArrowArrayStartAppending(array_.get()), NANOARROW_OK);
    ASSERT_EQ(reader_->InitArray(array_.get()), NANOARROW_OK);
  }

  int Read(const std::optional<Bytes>& value) {
    ArrowBufferView view;
    view.data.data = value ? value->data() : nullptr;
    view.size_bytes = value ? static_cast<int64_t>(value->size()) : -1;
    return reader_->Read(&view, static_cast<int32_t>(view.size_bytes), array_.get(),
                         &error_);
  }

  void Finish() {
    ASSERT_EQ(reader_->FinishArray(array_.get(), &error_), NANOARROW_OK);
    ASSERT_EQ(ArrowArrayFinishBuildingDefault(array_.get(), &error_), NANOARROW_OK)
        << error_.message;
    ASSERT_EQ(ArrowArrayViewInitFromSchema(view_.get(), schema_.get(), &error_),
              NANOARROW_OK);
    ASSERT_EQ(ArrowArrayViewSetArray(view_.get(), array_.get(), &error_), NANOARROW_OK)
        << error_.message;
  }

  PostgresType type_;
  nanoarrow::UniqueSchema schema_;
  nanoarrow::UniqueArray array_;
  nanoarrow::UniqueArrayView view_;
  std::unique_ptr<PostgresCopyFieldReader> reader_;
  ArrowError error_{};
};

TEST_F(RecordReadTest, ReadsInferredRecord) {
  Bytes first = Record({{kInt4Oid, Int4(1)}, {kTextOid, Text("a")}});
  ASSERT_NO_FATAL_FAILURE(Start(Infer(kAnonymousRecordOid, {first})));
  ASSERT_EQ(Read(first), NANOARROW_OK) << error_.message;
  ASSERT_EQ(Read(std::nullopt), NANOARROW_OK) << error_.message;
  ASSERT_EQ(Read(Record({{kInt4Oid, std::nullopt}, {kTextOid, Text("bc")}})),
            NANOARROW_OK)
      << error_.message;
  ASSERT_NO_FATAL_FAILURE(Finish());

  ASSERT_EQ(view_->length, 3);
  EXPECT_FALSE(ArrowArrayViewIsNull(view_.get(), 0));
  EXPECT_TRUE(ArrowArrayViewIsNull(view_.get(), 1));
  EXPECT_FALSE(ArrowArrayViewIsNull(view_.get(), 2));
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(view_->children[0], 0), 1);
  EXPECT_TRUE(ArrowArrayViewIsNull(view_->children[0], 2));
  ArrowStringView text = ArrowArrayViewGetStringUnsafe(view_->children[1], 2);
  EXPECT_EQ(std::string(text.data, static_cast<size_t>(text.size_bytes)), "bc");
}

TEST_F(RecordReadTest, ReadsNestedRecordsAndArrays) {
  Bytes value = Record({{kAnonymousRecordOid, Record({{kInt4Oid, Int4(7)}})},
                        {kAnonymousRecordArrayOid,
                         Array({Record({{kTextOid, Text("x")}}), std::nullopt})}});
  ASSERT_NO_FATAL_FAILURE(Start(Infer(kAnonymousRecordOid, {value})));
  ASSERT_EQ(Read(value), NANOARROW_OK) << error_.message;
  ASSERT_NO_FATAL_FAILURE(Finish());

  const ArrowArrayView* nested = view_->children[0];
  EXPECT_EQ(ArrowArrayViewGetIntUnsafe(nested->children[0], 0), 7);
  const ArrowArrayView* list = view_->children[1];
  EXPECT_EQ(ArrowArrayViewListChildOffset(list, 1), 2);
  const ArrowArrayView* items = list->children[0];
  EXPECT_FALSE(ArrowArrayViewIsNull(items, 0));
  EXPECT_TRUE(ArrowArrayViewIsNull(items, 1));
  ArrowStringView text = ArrowArrayViewGetStringUnsafe(items->children[0], 0);
  EXPECT_EQ(std::string(text.data, static_cast<size_t>(text.size_bytes)), "x");
}

TEST_F(RecordReadTest, ReadsNestedOpaqueRecord) {
  Bytes first = Record({{kInt4Oid, Int4(1)}, {kAnonymousRecordOid, std::nullopt}});
  ASSERT_NO_FATAL_FAILURE(Start(Infer(kAnonymousRecordOid, {first})));
  Bytes inner = Record({{kInt4Oid, Int4(2)}});
  ASSERT_EQ(Read(Record({{kInt4Oid, Int4(1)}, {kAnonymousRecordOid, inner}})),
            NANOARROW_OK)
      << error_.message;
  ASSERT_NO_FATAL_FAILURE(Finish());
  ArrowBufferView raw = ArrowArrayViewGetBytesUnsafe(view_->children[1], 0);
  EXPECT_EQ(Bytes(raw.data.as_uint8, raw.data.as_uint8 + raw.size_bytes), inner);
}

TEST_F(RecordReadTest, LaterFieldCountMismatchFails) {
  Bytes first = Record({{kInt4Oid, Int4(1)}, {kTextOid, Text("a")}});
  ASSERT_NO_FATAL_FAILURE(Start(Infer(kAnonymousRecordOid, {first})));
  EXPECT_EQ(Read(Record({{kInt4Oid, Int4(1)}})), EINVAL);
  EXPECT_THAT(error_.message,
              ::testing::HasSubstr("Anonymous record value has 1 fields but earlier "
                                   "values had 2"));
}

TEST_F(RecordReadTest, LaterFieldTypeMismatchFails) {
  Bytes first = Record({{kInt4Oid, Int4(1)}, {kTextOid, Text("a")}});
  ASSERT_NO_FATAL_FAILURE(Start(Infer(kAnonymousRecordOid, {first})));
  EXPECT_EQ(Read(Record({{kInt4Oid, Int4(1)}, {kInt4Oid, Int4(2)}})), EINVAL);
  EXPECT_THAT(error_.message,
              ::testing::HasSubstr(
                  "Anonymous record field f2 has type OID 23 but earlier values had "
                  "type OID 25"));
}

TEST_F(RecordReadTest, LaterNestedMismatchFails) {
  Bytes first = Record({{kAnonymousRecordOid, Record({{kInt4Oid, Int4(1)}})}});
  ASSERT_NO_FATAL_FAILURE(Start(Infer(kAnonymousRecordOid, {first})));
  EXPECT_EQ(Read(Record({{kAnonymousRecordOid, Record({{kTextOid, Text("a")}})}})),
            EINVAL);
  EXPECT_THAT(error_.message, ::testing::HasSubstr("field f1 has type OID 25"));
}

TEST_F(RecordReadTest, LaterArrayElementMismatchFails) {
  Bytes first = Array({Record({{kInt4Oid, Int4(1)}})});
  ASSERT_NO_FATAL_FAILURE(Start(Infer(kAnonymousRecordArrayOid, {first})));
  EXPECT_EQ(Read(Array({Int4(1)}, kInt4Oid)), EINVAL);
  EXPECT_THAT(error_.message,
              ::testing::HasSubstr("Expected array of anonymous records but got "
                                   "element type OID 23"));
}

}  // namespace adbcpq
