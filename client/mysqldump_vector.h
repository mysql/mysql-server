/* Copyright (c) 2026, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
   GNU General Public License, version 2.0, for more details.
*/

#ifndef MYSQLDUMP_VECTOR_H
#define MYSQLDUMP_VECTOR_H

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mysqldump {
namespace detail {

struct Ddl_token {
  std::size_t begin;
  std::size_t end;
  bool quoted;
};

/** Tokenize SHOW CREATE TABLE, not arbitrary user SQL. The connection uses
    backslash escapes in string literals. Backticks and ANSI double quotes
    delimit identifiers, whose quote characters are doubled. Keep byte offsets
    so that expressions, comments, names and options survive verbatim. */
inline bool ddl_tokens(std::string_view sql, std::vector<Ddl_token> *tokens) {
  for (std::size_t i = 0; i < sql.size();) {
    const unsigned char c = sql[i];
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
      ++i;
      continue;
    }
    if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
      const auto end = sql.find("*/", i + 2);
      if (end == std::string_view::npos) return false;
      i = end + 2;
      continue;
    }
    const auto start = i++;
    if (c == '`' || c == '"' || c == '\'') {
      bool closed = false;
      while (i < sql.size()) {
        if (sql[i] == '\\' && c == '\'') {
          if (++i == sql.size()) return false;
          ++i;
        } else if (sql[i++] == c) {
          if (i < sql.size() && sql[i] == c) {
            ++i;
          } else {
            closed = true;
            break;
          }
        }
      }
      if (!closed) return false;
      tokens->push_back({start, i, true});
    } else {
      const auto is_word = [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '_' || ch == '$' || ch >= 128;
      };
      if (is_word(c)) {
        while (i < sql.size() && is_word(sql[i])) ++i;
      }
      tokens->push_back({start, i, false});
    }
  }
  return true;
}

inline bool keyword(std::string_view sql, const Ddl_token &token,
                    std::string_view expected) {
  if (token.quoted || token.end - token.begin != expected.size()) return false;
  for (std::size_t i = 0; i < expected.size(); ++i) {
    char c = sql[token.begin + i];
    if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    if (c != expected[i]) return false;
  }
  return true;
}

inline bool is_ivf_index(std::string_view sql,
                         const std::vector<Ddl_token> &tokens,
                         std::size_t first, std::size_t end) {
  const auto at = [&](std::size_t i, std::string_view text) {
    return i < end && keyword(sql, tokens[i], text);
  };
  if (!at(first, "VECTOR") || !at(first + 1, "INDEX") || !at(first + 3, "("))
    return false;
  int depth = 1;
  for (std::size_t i = first + 4; i < end; ++i) {
    if (at(i, "(")) ++depth;
    if (at(i, ")") && --depth == 0)
      return at(i + 1, "USING") && at(i + 2, "IVF_AUX_TABLE");
  }
  return false;
}
}  // namespace detail

/** Remove IVF_AUX_TABLE definitions from SHOW CREATE TABLE for recreation
    after loading the rows needed to train their centroids and quantization.
    Other clauses are retained. Deferred definitions are complete ADD clauses,
    without the ADD keyword. Return false for malformed input; never silently
    drop DDL. */
inline bool defer_ivf_indexes(std::string_view sql, std::string *create,
                              std::vector<std::string> *deferred) {
  std::vector<detail::Ddl_token> tokens;
  if (!detail::ddl_tokens(sql, &tokens)) return false;
  const auto at = [&](std::size_t i, std::string_view text) {
    return detail::keyword(sql, tokens[i], text);
  };
  std::size_t open = 0;
  while (open < tokens.size() && !at(open, "(")) ++open;
  if (open == tokens.size()) return false;
  std::string kept(sql.substr(0, tokens[open].end));
  std::vector<std::string> removed;
  std::size_t first = open + 1, begin = tokens[open].end;
  int depth = 1;
  bool have_kept = false;
  for (std::size_t i = first; i < tokens.size(); ++i) {
    if (at(i, "(")) ++depth;
    if (at(i, ")")) --depth;
    if (depth == 0 || (depth == 1 && at(i, ","))) {
      if (first == i) return false;
      if (detail::is_ivf_index(sql, tokens, first, i)) {
        removed.emplace_back(sql.substr(tokens[first].begin,
                                        tokens[i].begin - tokens[first].begin));
      } else {
        if (have_kept) kept += ',';
        kept.append(sql.substr(begin, tokens[i].begin - begin));
        have_kept = true;
      }
      if (depth == 0) {
        if (!have_kept) return false;
        kept.append(sql.substr(tokens[i].begin));
        *create = removed.empty() ? std::string(sql) : std::move(kept);
        *deferred = std::move(removed);
        return true;
      }
      first = i + 1;
      begin = tokens[i].end;
    }
  }
  return false;
}
}  // namespace mysqldump
#endif  // MYSQLDUMP_VECTOR_H
