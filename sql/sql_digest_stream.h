/* Copyright (c) 2008, 2026, Oracle and/or its affiliates.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is designed to work with certain software (including
  but not limited to OpenSSL) that is licensed under separate terms,
  as designated in a particular file or component or in included license
  documentation.  The authors of MySQL hereby grant you an additional
  permission to link the program and your derivative works with the
  separately licensed software that they have either included with
  the program or referenced in the documentation.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License, version 2.0, for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#ifndef SQL_DIGEST_STREAM_H
#define SQL_DIGEST_STREAM_H

/**
  @file
  Digest token collection and identifier case folding.

  After successful parsing of an eligible statement, fold marked ASCII
  uppercase letters in the digest only. For ordinary SQL names, column names
  and aliases are eligible. Table names, table aliases, CTE names, and
  database names are eligible only when @c lower_case_table_names is nonzero.
  Optimizer hints use their own name matching rules. Multibyte characters
  are left unchanged.

  DDL can preserve name spelling, and SET and LOAD can use it as data.
  Within an eligible statement, unmark names whose spelling is observable,
  such as UDF arguments, with Lex_input_stream::unfold_digest_names().
*/

#include <cstdint>

#include "prealloced_array.h"
#include "sql/sql_digest.h"

struct CHARSET_INFO;
union Lexer_yystype;

/**
  Per-statement scratch state for identifier case folding.

  Each Ident represents one occurrence stored in the digest. It links the
  raw query position to the token buffer offset so parser actions can mark
  candidates without changing the stored bytes during parsing.

  The THD owns the reusable context for normal parsing. STATEMENT_DIGEST()
  uses a separate context owned by Thd_parse_modifier. For each statement,
  digest_begin_case_folding() attaches the context to the digest state and
  digest_end_case_folding() clears and detaches it, even if no folds apply.
*/
struct Digest_fold_context {
  struct Ident {
    const char *raw_start;
    uint32_t token_offset;
    /**
      Whether this occurrence is marked for folding.

      Defer rewriting the digest until parsing succeeds and the statement
      permits folding. This lets later semantic checks revoke the mark without
      restoring bytes, for example when a UDF can observe argument spelling.
    */
    bool fold;
    /** Whether the occurrence is from a hint. Mark it by index, not range. */
    bool hint;
    /**
      Whether the stored name uses the system character set.

      The digest can contain names in both character sets: the lexer stores
      ordinary SQL names and unconverted hint names in the client character
      set, while some quoted hint names are converted to the system character
      set. Use the stored name's character set to avoid folding a byte within
      a multibyte character as if it were an ASCII letter.
    */
    bool converted;
  };
  static constexpr uint32_t INLINE_IDENTS = 32;

  Digest_fold_context() = default;
  Digest_fold_context(const Digest_fold_context &) = delete;
  Digest_fold_context &operator=(const Digest_fold_context &) = delete;

  /** Clear candidates, release heap storage, and reset the failure flag. */
  void clear();

  /**
    Folding candidates for this statement, in raw query order.

    Each entry represents a SQL or hint identifier occurrence that was fully
    stored in the digest, is well-formed, and contains at least one ASCII
    uppercase letter. The grammar determines which candidates to mark for
    folding; unmarked candidates remain in the array.

    A candidate ID uniquely identifies an entry within this context for the
    current statement. It is the entry's one-based index in @c m_idents, not
    a byte offset in the digest. Zero means no candidate.
  */
  Prealloced_array<Ident, INLINE_IDENTS> m_idents{PSI_INSTRUMENT_ME};
  const CHARSET_INFO *m_client_charset;
  bool m_allocation_failed{false};
#ifndef NDEBUG
  bool m_in_use{false};
#endif
};

/**
  State data storage for @c digest_start, @c digest_add_token.
  This structure extends the @c sql_digest_storage structure
  with temporary state used only during parsing.
*/
struct sql_digest_state {
  /**
    Index, in the digest token array, of the last peekable position.
    Reduce rules used in the digest computation can not
    apply to tokens seen before an identifier,
    because an identifier uses a variable length storage.
    Likewise, peek code can not backtrack before
    a by numeric column token, because of the extra value stored.
    Fortunately, once an id or a by numeric column token is stored,
    no additional rule will reduce this further,
    so there is never a need to backtrack in the digest stream
    on variable length records.
    @sa digest_add_token
  */
  int m_last_peekable_index;
  sql_digest_storage m_digest_storage;
  /** Non null while identifier case folding is active for this statement. */
  Digest_fold_context *m_fold{nullptr};

  /**
    Reset the digest to use the supplied token buffer.

    End any active folding session before resetting the digest state.

    @param token_array writable buffer for digest tokens
    @param length      buffer capacity in bytes
  */
  inline void reset(unsigned char *token_array, uint length) {
    m_last_peekable_index = 0;
    m_digest_storage.reset(token_array, length);
    m_fold = nullptr;
  }

  inline bool is_empty() const { return m_digest_storage.is_empty(); }
};
typedef struct sql_digest_state sql_digest_state;

sql_digest_state *digest_add_token(sql_digest_state *state, uint token,
                                   Lexer_yystype *yylval);

sql_digest_state *digest_reduce_token(sql_digest_state *state, uint token_left,
                                      uint token_right);

sql_digest_state *digest_adjust_by_numeric_column_token(sql_digest_state *state,
                                                        ulonglong value);

/**
  Enable identifier case folding for the statement about to be parsed.

  Leave folding disabled if @p ctx is null or the buffer capacity is zero.

  @param[in,out] state initialized digest state
  @param[in,out] ctx   unused folding context with no candidates, or null
  @param cs           client character set of the statement
*/
void digest_begin_case_folding(sql_digest_state *state,
                               Digest_fold_context *ctx,
                               const CHARSET_INFO *cs);

/**
  Register a stored identifier that can be folded.

  Register names in strictly increasing order of their positions in the raw
  query. If allocating a candidate fails, skip folding for the whole statement.

  @param[in,out] state digest state holding the folding context
  @param raw_start    start of the identifier in the raw query
  @param offset       byte offset of the complete token just stored
  @param hint         whether the identifier belongs to an optimizer hint
  @param converted    whether the stored name uses the system character set

  @return Identifier candidate ID (one-based index in
          Digest_fold_context::m_idents), or 0 if not registered.
*/
uint32_t digest_register_ident(sql_digest_state *state, const char *raw_start,
                               size_t offset, bool hint = false,
                               bool converted = false);

/**
  Mark a hint identifier for folding without changing its stored bytes.

  A nonzero ID must refer to an identifier from an optimizer hint.

  @param[in,out] state digest state holding the folding context
  @param index        identifier candidate ID from digest_register_ident()
                      for this context (one-based index in
                      Digest_fold_context::m_idents), or 0 to do nothing
*/
void digest_mark_hint_ident(sql_digest_state *state, uint32_t index);

/**
  Mark or unmark identifiers whose starting positions are in a query range.

  Mark only ordinary SQL names, but unmark both SQL and hint names. Do not
  change any stored bytes.

  @param[in,out] state digest state holding the folding context
  @param start        inclusive start of the range in the raw query
  @param end          exclusive end of the range in the raw query
  @param fold         whether to mark instead of unmark
*/
void digest_mark_idents(sql_digest_state *state, const char *start,
                        const char *end, bool fold);

/**
  Finish identifier case folding and detach the folding context.

  Apply marked folds only if requested and no candidate allocation failed.
  Clear the active context even when leaving the digest bytes unchanged.

  @param[in,out] state digest state to finalize
  @param keep         whether to apply the marked folds
*/
void digest_end_case_folding(sql_digest_state *state, bool keep);

#endif
