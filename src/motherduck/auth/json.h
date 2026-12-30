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

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

struct yyjson_doc;

namespace adbcpq::auth {

/// \brief A parsed JSON object, for reading the members of a response.
class JsonObject {
 public:
  /// \brief Parse standard JSON; the result is invalid unless the text is one
  ///   object.
  static JsonObject Parse(std::string_view text);

  bool valid() const { return doc_ != nullptr; }

  /// \brief A string member, or nullopt if it's missing or not a string.
  std::optional<std::string> GetString(const char* key) const;

  /// \brief The integer part of a number member, or nullopt if it's missing or
  ///   not a number.
  std::optional<int64_t> GetInt(const char* key) const;

 private:
  struct Deleter {
    void operator()(yyjson_doc* doc) const;
  };

  explicit JsonObject(yyjson_doc* doc) : doc_(doc) {}

  std::unique_ptr<yyjson_doc, Deleter> doc_;
};

/// \brief The text of credentials.json.failure: when a login failed (µs since
///   the epoch), through which Auth0 application, its ADBC status code and
///   message; nullopt if a string isn't valid UTF-8.
std::optional<std::string> LoginFailureJson(int64_t at_us, std::string_view client_id,
                                            int code, std::string_view message);

/// \brief A credentials file's text with motherduck_token set to token, or
///   removed if token is nullopt, keeping the file's other members, such as
///   other tools' saved profiles.
///
/// \param existing The file's text, which may start with a UTF-8 byte order
///   mark. Empty or blank starts a new file.
/// \return nullopt if existing isn't a JSON object, or has a version other than
///   1: another tool may be writing it, or it's in a format this driver doesn't
///   know, so it mustn't be replaced. Also nullopt if token isn't valid UTF-8.
///   Empty if only the version is left, so the file can be deleted.
std::optional<std::string> UpdateCredentialsJson(std::string_view existing,
                                                 std::optional<std::string_view> token);

}  // namespace adbcpq::auth
