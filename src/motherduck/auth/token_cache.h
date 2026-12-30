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

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "auth/login.h"
#include "driver/framework/status.h"

/// \file token_cache.h
/// Where browser login's MotherDuck token comes from: memory, then the credentials
/// file, then a login. The file holds {"version": 1, "motherduck_token": "<token>"}
/// and may hold other tools' members, such as profiles, which are kept.

namespace adbcpq::auth {
using adbc::driver::Status;

class CredentialsLock;

struct Credentials {
  /// \brief The MotherDuck token, the password for the Postgres endpoint.
  std::string token;
  /// \brief The organization's Postgres endpoint host, if requested.
  std::string host;
  /// \brief Whether the token comes from a login just now, so that logging in
  ///   again if the endpoint rejects it would be pointless.
  bool fresh = false;
};

/// \brief MotherDuck tokens from browser login, cached in memory and in the
///   credentials file.
///
/// Thread-safe. Logins are serialized across the process, and across processes
/// sharing the credentials file, so concurrent connections wait for one login
/// rather than each starting their own, and share its outcome, including a
/// failure: in other processes too, through credentials.json.failure. After a
/// denied login, the account (credentials file, client ID and API origin)
/// doesn't open the browser again for a minute.
class TokenCache {
 public:
  TokenCache(LoginEnvironment env, LoginOptions options)
      : env_(std::move(env)), options_(std::move(options)) {}

  /// \brief When a connection attempt began, to tell which logins failed during it.
  struct Attempt {
    /// \brief The logins the process had finished.
    uint64_t logins = 0;
    /// \brief The wall-clock time, to compare with other processes' logins.
    std::chrono::system_clock::time_point started;
  };

  /// \brief An attempt that begins now; pass it to each Get of the attempt.
  static Attempt BeginAttempt();

  /// \brief Credentials to connect with, logging in through the browser unless a
  ///   saved token is usable.
  ///
  /// \param need_host Also look up the organization's Postgres endpoint.
  /// \param attempt The connection attempt. A login of the account that failed
  ///   during it, in this process or another, fails this Get too.
  Status Get(bool need_host, Credentials* credentials, const Attempt& attempt);

  /// \brief Get, for a connection attempt that begins now.
  Status Get(bool need_host, Credentials* credentials) {
    return Get(need_host, credentials, BeginAttempt());
  }

  /// \brief Handle a token the Postgres endpoint rejected.
  ///
  /// Forgets the token, so the next Get logs in again, if the MotherDuck API
  /// rejects it too. The endpoint's error only hints at the cause, while the API
  /// answers for the token itself.
  ///
  /// \return Whether getting credentials again may help: the token was forgotten,
  ///   or another connection already replaced it.
  bool Reject(const std::string& token);

 private:
  using Deadline = std::optional<std::chrono::steady_clock::time_point>;

  // The login timeout from now, if there is one.
  Deadline LockDeadline() const;
  Status LockCredentials(const std::filesystem::path& path, const Deadline& deadline,
                         std::unique_ptr<CredentialsLock>* lock) const;
  Status Login(const std::filesystem::path& path, const std::string& rejected,
               const Deadline& deadline, const Attempt& attempt, bool* fresh);
  void ForgetLocked(const std::filesystem::path& path, const Deadline& deadline);

  const LoginEnvironment env_;
  const LoginOptions options_;
  std::string token_;
  std::string host_;
};

/// \brief The lock that serializes logins across processes sharing a credentials
///   file. Released when destroyed, or by the OS if the process ends.
class CredentialsLock {
 public:
  /// \brief Take the lock of the credentials file at path.
  ///
  /// \param block Wait while another process holds it. Otherwise a lock held
  ///   elsewhere leaves *lock empty and returns OK.
  static Status Acquire(const std::filesystem::path& path,
                        std::unique_ptr<CredentialsLock>* lock, bool block = true);

  CredentialsLock(const CredentialsLock&) = delete;
  CredentialsLock& operator=(const CredentialsLock&) = delete;
  ~CredentialsLock();

 private:
  explicit CredentialsLock(intptr_t handle) : handle_(handle) {}

  // A file descriptor, or a Windows HANDLE.
  intptr_t handle_;
};

/// \brief A failed login, recorded in credentials.json.failure by the process that
///   ran it, so that connection attempts in other processes that waited for it
///   fail with it too, instead of opening the browser again. A successful login
///   removes it.
struct LoginFailure {
  std::chrono::system_clock::time_point at;
  /// \brief The Auth0 application: only logins through the same one share it.
  std::string client_id;
  AdbcStatusCode code = ADBC_STATUS_OK;
  std::string message;
};

/// \brief Record a failed login of the credentials file at path.
Status RecordLoginFailure(const std::filesystem::path& path, const LoginFailure& failure);

/// \brief The recorded failed login, or nullopt if there's none or it's unreadable.
std::optional<LoginFailure> ReadLoginFailure(const std::filesystem::path& path);

void RemoveLoginFailure(const std::filesystem::path& path);

/// \brief A login in progress, announced in credentials.json.login by the process
///   holding the credentials lock, so waiters know how long to wait.
struct LoginAnnouncement {
  /// \brief For error messages only: in another PID namespace it means nothing.
  int64_t pid = 0;
  /// \brief When the login ends at the latest.
  std::chrono::system_clock::time_point until;

  bool operator==(const LoginAnnouncement&) const = default;
};

/// \brief Announce that this process is logging in through the credentials file
///   at path until at most until.
Status AnnounceLogin(const std::filesystem::path& path,
                     std::chrono::system_clock::time_point until);

/// \brief The announced login, or nullopt if there's none or it's unreadable.
std::optional<LoginAnnouncement> ReadLoginAnnouncement(const std::filesystem::path& path);

void RemoveLoginAnnouncement(const std::filesystem::path& path);

/// \brief Whether someone other than the user can write to a directory with this
///   POSIX mode, owner and group, so the driver mustn't keep a token in it.
///
/// \param user The effective user; root may use another user's directory.
/// \param private_group The user's own group, which has no other members, if
///   there is one: on Debian and Ubuntu, with umask 002, directories are
///   group-writable for it.
bool OthersCanWrite(uint32_t mode, uint32_t owner, uint32_t group, uint32_t user,
                    std::optional<uint32_t> private_group);

/// \brief The credentials file in $MOTHERDUCK_HOME, or ~/.motherduck:
///   credentials.json for the production API, which other MotherDuck tools share,
///   and credentials.<host>.json for another api_origin, such as staging's, so
///   its tokens never replace or delete production's.
Status CredentialsPath(std::filesystem::path* path,
                       std::string_view api_origin = kDefaultApiOrigin);

/// \brief The saved token, or nullopt if the file is missing or not a credentials
///   file.
std::optional<std::string> LoadSavedToken(const std::filesystem::path& path);

/// \brief Set the file's motherduck_token atomically, keeping its other members;
///   create it, readable only by the user, if it's missing.
Status SaveToken(const std::filesystem::path& path, std::string_view token);

/// \brief Remove the file's motherduck_token if it's still this token, and the
///   file if nothing else is left in it.
void RemoveSavedToken(const std::filesystem::path& path, std::string_view token);

}  // namespace adbcpq::auth
