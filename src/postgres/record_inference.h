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

// Infer the fields of anonymous records from their values. Generic PostgreSQL,
// not a MotherDuck rule.

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "postgres_type.h"

namespace adbcpq {

// An anonymous record (such as ROW(1, 'a')) has no type of its own in pg_type,
// so a result's column type says only "record". Its binary value carries each
// field's OID, so the fields can be learned from the values themselves.
//
// Feed the column's values to Observe in order, until Complete() or the rows run
// out, then call Resolve. The result reader feeds it at most the first 1024
// rows, reading streamed packets ahead to get them.
//
// Fields are named f1, f2, ..., as PostgreSQL names them. A field whose type is
// still unknown at the end (a record that was always NULL, or an array that
// never held a record) stays opaque binary. So does the whole column when it
// never held a value, or when its values disagree on the number or types of
// fields.
//
// Only result rows can show the fields. A statement's description (as used by
// ExecuteSchema) has no rows, so it reports these columns as opaque.
class AnonymousRecordInference {
 public:
  // Whether oid is an anonymous record type whose fields need inferring.
  static bool Applies(uint32_t oid);

  explicit AnonymousRecordInference(uint32_t oid);
  ~AnonymousRecordInference();
  AnonymousRecordInference(AnonymousRecordInference&&) noexcept;
  AnonymousRecordInference& operator=(AnonymousRecordInference&&) noexcept;

  // Learn from one binary value. len < 0 is NULL.
  void Observe(const uint8_t* data, int32_t len);

  // Whether every field, at every depth, has a known type. Once true, more
  // values cannot change the result.
  bool Complete() const;

  // The inferred type. Types that are not records come from resolver.
  PostgresType Resolve(PostgresTypeResolver& resolver) const;

 private:
  struct Node;
  std::unique_ptr<Node> root_;
  bool inconsistent_ = false;
};

}  // namespace adbcpq
