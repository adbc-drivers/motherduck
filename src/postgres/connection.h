// Copyright (c) 2026 ADBC Drivers Contributors
//
// This file has been modified from its original version, which is
// under the Apache License:
//
// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <arrow-adbc/adbc.h>
#include <libpq-fe.h>

#include "driver/framework/status.h"
#include "postgres_type.h"

namespace adbc::driver {
struct GetObjectsHelper;
}  // namespace adbc::driver

namespace adbcpq {
class PostgresDatabase;
class PqResultArrayReader;
class PostgresConnection {
 public:
  PostgresConnection()
      : database_(nullptr),
        conn_(nullptr),
        cancel_(nullptr),
        autocommit_(true),
        use_copy_(true) {}
  virtual ~PostgresConnection() = default;

  AdbcStatusCode Cancel(struct AdbcError* error);
  AdbcStatusCode Commit(struct AdbcError* error);
  virtual AdbcStatusCode GetInfo(struct AdbcConnection* connection,
                                 const uint32_t* info_codes, size_t info_codes_length,
                                 struct ArrowArrayStream* out, struct AdbcError* error);
  AdbcStatusCode GetObjects(struct AdbcConnection* connection, int depth,
                            const char* catalog, const char* db_schema,
                            const char* table_name, const char** table_types,
                            const char* column_name, struct ArrowArrayStream* out,
                            struct AdbcError* error);
  AdbcStatusCode GetOption(const char* option, char* value, size_t* length,
                           struct AdbcError* error);
  AdbcStatusCode GetOptionBytes(const char* option, uint8_t* value, size_t* length,
                                struct AdbcError* error);
  AdbcStatusCode GetOptionDouble(const char* option, double* value,
                                 struct AdbcError* error);
  AdbcStatusCode GetOptionInt(const char* option, int64_t* value,
                              struct AdbcError* error);
  virtual AdbcStatusCode GetStatistics(const char* catalog, const char* db_schema,
                                       const char* table_name, bool approximate,
                                       struct ArrowArrayStream* out,
                                       struct AdbcError* error);
  virtual AdbcStatusCode GetStatisticNames(struct ArrowArrayStream* out,
                                           struct AdbcError* error);
  virtual AdbcStatusCode GetTableSchema(const char* catalog, const char* db_schema,
                                        const char* table_name,
                                        struct ArrowSchema* schema,
                                        struct AdbcError* error);
  virtual AdbcStatusCode GetTableTypes(struct AdbcConnection* connection,
                                       struct ArrowArrayStream* out,
                                       struct AdbcError* error);
  AdbcStatusCode Init(struct AdbcDatabase* database, struct AdbcError* error);
  AdbcStatusCode Release(struct AdbcError* error);
  AdbcStatusCode Rollback(struct AdbcError* error);
  virtual AdbcStatusCode SetOption(const char* key, const char* value,
                                   struct AdbcError* error);
  AdbcStatusCode SetOptionBytes(const char* key, const uint8_t* value, size_t length,
                                struct AdbcError* error);
  AdbcStatusCode SetOptionDouble(const char* key, double value, struct AdbcError* error);
  AdbcStatusCode SetOptionInt(const char* key, int64_t value, struct AdbcError* error);

  PGconn* conn() const { return conn_; }
  // The stream currently reading from conn_, if any. Any new command on this
  // connection has to finish that read first, whichever statement starts it.
  void TrackActiveReader(const std::shared_ptr<PqResultArrayReader>& reader);
  std::shared_ptr<PqResultArrayReader> ActiveReader() const;
  AdbcStatusCode FinishActiveReader(struct AdbcError* error);
  // The reader that opened a transaction could not commit or roll it back.
  void NoteAbandonedTransaction() { abandoned_txn_ = true; }
  // A reader sent a cancel inside the caller's transaction, which aborts it.
  // MotherDuck still reports the transaction as open, so Commit checks this.
  void NoteCancelledTransaction() { cancelled_txn_ = true; }
  // Fails with INVALID_STATE if a cancel aborted the transaction that the
  // server still reports as open. Call before sending anything into it.
  AdbcStatusCode CheckTransactionNotCancelled(struct AdbcError* error);
  bool disconnected() const { return disconnected_.load(); }
  const std::shared_ptr<PostgresTypeResolver>& type_resolver() const {
    return type_resolver_;
  }
  bool autocommit() const { return autocommit_; }
  bool use_copy() const { return use_copy_; }
  std::string_view VendorName();
  const std::array<int, 3>& VendorVersion();

  /// \brief The columns of a table or view, as a record type.
  ///
  /// Runs an empty query on qualified_name, an already quoted name, so the name
  /// resolves as in any query: through the search path, and ignoring case where
  /// the server does. A missing table fails with 42P01 (NOT_FOUND). Unlike a
  /// catalog lookup, this needs SELECT on the table.
  adbc::driver::Status DescribeTable(const std::string& qualified_name,
                                     PostgresType* columns);

 protected:
  virtual std::unique_ptr<adbc::driver::GetObjectsHelper> MakeGetObjectsHelper();

 private:
  friend class PostgresStatement;

  AdbcStatusCode EnsureTransaction(struct AdbcError* error);
  AdbcStatusCode RollbackAbandonedTransaction(struct AdbcError* error);
  // COMMIT the open transaction, failing with INVALID_STATE rather than
  // reporting success if it was aborted. for_autocommit words the errors for
  // enabling autocommit rather than Commit.
  AdbcStatusCode CommitOpenTransaction(bool for_autocommit, struct AdbcError* error);

  std::shared_ptr<PostgresDatabase> database_;
  std::shared_ptr<PostgresTypeResolver> type_resolver_;
  PGconn* conn_;
  PGcancel* cancel_;
  // Guards active_reader_. Cancel runs on another thread from the read.
  mutable std::mutex active_reader_mu_;
  std::weak_ptr<PqResultArrayReader> active_reader_;
  // Set before PQfinish. A reader destroyed after that only frees results.
  std::atomic<bool> disconnected_{false};
  // A reader gave up a transaction it could not commit or roll back.
  bool abandoned_txn_ = false;
  // A cancel reached the caller's transaction. Cleared when it ends.
  bool cancelled_txn_ = false;
  bool autocommit_;
  bool use_copy_;
  std::vector<std::pair<std::string, std::string>> post_init_options_;
};
}  // namespace adbcpq
