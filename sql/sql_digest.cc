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

/*
  This code needs extra visibility in the lexer structures
*/

#include "sql/sql_digest.h"

#include <algorithm>
#include <cassert>
#include <functional>
#include "lex_string.h"

#include "my_byteorder.h"
#include "my_dbug.h"
#include "my_inttypes.h"
#include "my_macros.h"
#include "my_sys.h"
#include "mysql/strings/m_ctype.h"
#include "mysql_com.h"
#include "sha2.h"                   // SHA256
#include "sql/lexer_yystype.h"      // Lexer_yystype
#include "sql/sql_digest_stream.h"  // sql_digest_state
#include "sql/sql_yacc.h"           // Generated code.
#include "sql_string.h"             // String
#include "template_utils.h"

#define LEX_TOKEN_WITH_DEFINITION
#include "sql/lex_token.h"

#define SIZE_OF_A_TOKEN 2

/* int stored using 4 bytes */
#define SIZE_OF_BY_NUMERIC_COLUMN_VALUE 4

ulong max_digest_length = 0;
ulong get_max_digest_length() { return max_digest_length; }

/**
  Read a single token from token array.
*/
inline uint read_token(const sql_digest_storage *digest_storage, uint index,
                       uint *tok) {
  const size_t safe_byte_count = digest_storage->m_byte_count;

  if (index + SIZE_OF_A_TOKEN <= safe_byte_count &&
      safe_byte_count <= digest_storage->m_token_array_length) {
    const unsigned char *src = &digest_storage->m_token_array[index];
    *tok = src[0] | (src[1] << 8);
    return index + SIZE_OF_A_TOKEN;
  }

  /* The input byte stream is exhausted. */
  *tok = 0;
  return MAX_DIGEST_STORAGE_SIZE + 1;
}

/**
  Store a single token in token array.
*/
inline void store_token(sql_digest_storage *digest_storage, uint token) {
  /* WRITE: ok to assert, storing a token is race free. */
  assert(digest_storage->m_byte_count <= digest_storage->m_token_array_length);

  if (digest_storage->m_byte_count + SIZE_OF_A_TOKEN <=
      digest_storage->m_token_array_length) {
    unsigned char *dest =
        &digest_storage->m_token_array[digest_storage->m_byte_count];
    dest[0] = token & 0xff;
    dest[1] = (token >> 8) & 0xff;
    digest_storage->m_byte_count += SIZE_OF_A_TOKEN;
  } else {
    digest_storage->m_full = true;
  }
}

/**
  Read an identifier from token array.
*/
inline uint read_identifier(const sql_digest_storage *digest_storage,
                            uint index, const char **id_string,
                            int *id_length) {
  uint new_index;
  const uint safe_byte_count = digest_storage->m_byte_count;

  /* READ: never assert on data, reading can be racy when used concurrently
   * (pfs). */

  /*
    token + length + string are written in an atomic way,
    so we do always expect a length + string here
  */

  uint bytes_needed = SIZE_OF_A_TOKEN;
  /* If we can read token and identifier length */
  if ((safe_byte_count <= digest_storage->m_token_array_length) &&
      (index + bytes_needed) <= safe_byte_count) {
    const unsigned char *src = &digest_storage->m_token_array[index];
    /* Read the length of identifier */
    const uint length = src[0] | (src[1] << 8);
    bytes_needed += length;
    /* If we can read entire identifier from token array */
    if ((index + bytes_needed) <= safe_byte_count) {
      *id_string = pointer_cast<const char *>(src) + 2;
      *id_length = length;

      new_index = index + bytes_needed;
      return new_index;
    }
  }

  /* The input byte stream is exhausted. */
  return MAX_DIGEST_STORAGE_SIZE + 1;
}

/**
  Store an identifier in token array.
*/
inline void store_token_identifier(sql_digest_storage *digest_storage,
                                   uint token, size_t id_length,
                                   const char *id_name) {
  /* WRITE: ok to assert, storing a token is race free. */
  assert(digest_storage->m_byte_count <= digest_storage->m_token_array_length);

  const size_t bytes_needed = 2 * SIZE_OF_A_TOKEN + id_length;
  if (digest_storage->m_byte_count + bytes_needed <=
      (unsigned int)digest_storage->m_token_array_length) {
    unsigned char *dest =
        &digest_storage->m_token_array[digest_storage->m_byte_count];
    /* Write the token */
    dest[0] = token & 0xff;
    dest[1] = (token >> 8) & 0xff;
    /* Write the string length */
    dest[2] = id_length & 0xff;
    dest[3] = (id_length >> 8) & 0xff;
    /* Write the string data */
    if (id_length > 0) {
      memcpy((char *)(dest + 4), id_name, id_length);
    }
    digest_storage->m_byte_count += bytes_needed;
  } else {
    digest_storage->m_full = true;
  }
}

/**
  Read a numeric column value from token array.
*/
inline uint read_by_numeric_column_value(
    const sql_digest_storage *digest_storage, uint index, ulonglong *value) {
  uint new_index;
  const uint safe_byte_count = digest_storage->m_byte_count;

  /* READ: never assert on data, reading can be racy when used concurrently
   * (pfs). */

  /*
    token + value are written in an atomic way,
    so we do always expect a value here
  */

  uint bytes_needed = SIZE_OF_BY_NUMERIC_COLUMN_VALUE;
  /* If we can read token and identifier length */
  if ((safe_byte_count <= digest_storage->m_token_array_length) &&
      (index + bytes_needed) <= safe_byte_count) {
    const unsigned char *src = &digest_storage->m_token_array[index];
    /* If we can read entire value from token array */
    if ((index + bytes_needed) <= safe_byte_count) {
      ulonglong val;

      val = src[3];
      val <<= 8;
      val += src[2];
      val <<= 8;
      val += src[1];
      val <<= 8;
      val += src[0];

      *value = val;

      new_index = index + bytes_needed;
      return new_index;
    }
  }

  /* The input byte stream is exhausted. */
  *value = 0;
  return MAX_DIGEST_STORAGE_SIZE + 1;
}

/**
  Store an TOK_BY_NUMERIC_COLUMN in token array.
*/
void store_by_numeric_column_token(sql_digest_storage *digest_storage,
                                   ulonglong value) {
  /* WRITE: ok to assert, storing a token is race free. */
  assert(digest_storage->m_byte_count <= digest_storage->m_token_array_length);

  const size_t bytes_needed = SIZE_OF_A_TOKEN + SIZE_OF_BY_NUMERIC_COLUMN_VALUE;
  if (digest_storage->m_byte_count + bytes_needed <=
      (unsigned int)digest_storage->m_token_array_length) {
    unsigned char *dest =
        &digest_storage->m_token_array[digest_storage->m_byte_count];
    /* Write the token */
    const uint token = TOK_BY_NUMERIC_COLUMN;
    dest[0] = token & 0xff;
    dest[1] = (token >> 8) & 0xff;
    /* Write the token value (4 bytes) */
    ulonglong val = value;
    dest[2] = val & 0xff;
    val >>= 8;
    dest[3] = val & 0xff;
    val >>= 8;
    dest[4] = val & 0xff;
    val >>= 8;
    dest[5] = val & 0xff;
    /* Adjust the length used. */
    digest_storage->m_byte_count += bytes_needed;
  } else {
    digest_storage->m_full = true;
  }
}

void compute_digest_hash(const sql_digest_storage *digest_storage,
                         unsigned char *hash) {
  static_assert(DIGEST_HASH_SIZE == SHA256_DIGEST_LENGTH,
                "DIGEST is no longer SHA256, fix compute_digest_hash()");

  SHA_EVP256(digest_storage->m_token_array, digest_storage->m_byte_count, hash);
}

/*
  Iterate token array and updates digest_text.
*/
void compute_digest_text(const sql_digest_storage *digest_storage,
                         String *digest_text) {
  assert(digest_storage != nullptr);
  const uint byte_count = digest_storage->m_byte_count;
  String *digest_output = digest_text;
  uint tok = 0;
  uint current_byte = 0;
  lex_token_string *tok_data;

  /*
    When a space needs to be appended, set add_space to true,
    and delay actually adding the space until the next token
    is found.
    This is to prevent printing digest text
    with a trailing space character.
  */
  bool add_space = false;

  /* Reset existing data */
  digest_output->length(0);

  if (byte_count > digest_storage->m_token_array_length) {
    digest_output->append("\0", 1);
    return;
  }

  /* Convert text to utf8 */
  const CHARSET_INFO *from_cs =
      get_charset(digest_storage->m_charset_number, MYF(0));
  const CHARSET_INFO *to_cs = &my_charset_utf8mb3_bin;

  if (from_cs == nullptr) {
    /*
      Can happen, as we do dirty reads on digest_storage,
      which can be written to in another thread.
    */
    digest_output->append("\0", 1);
    return;
  }

  char id_buffer[NAME_LEN + 1] = {'\0'};
  const char *id_string;
  size_t id_length;
  const bool convert_text = !my_charset_same(from_cs, to_cs);

  while (current_byte < byte_count) {
    current_byte = read_token(digest_storage, current_byte, &tok);

    if (tok <= 0 || tok >= array_elements(lex_token_array) ||
        current_byte > max_digest_length) {
      return;
    }

    tok_data = &lex_token_array[tok];

    switch (tok) {
      /* All identifiers are printed with their name. */
      case IDENT:
      case IDENT_QUOTED:
      case TOK_IDENT:
      case TOK_IDENT_AT: {
        const char *id_ptr = nullptr;
        int id_len = 0;
        uint err_cs = 0;

        /* Get the next identifier from the storage buffer. */
        current_byte =
            read_identifier(digest_storage, current_byte, &id_ptr, &id_len);
        if (current_byte > max_digest_length) {
          /* Truncation */
          return;
        }

        if (convert_text) {
          /* Verify that the converted text will fit. */
          if (to_cs->mbmaxlen * id_len > NAME_LEN) {
            if (add_space) {
              digest_output->append(" ", 1);
              add_space = false;
            }

            digest_output->append("...", 3);
            break;
          }
          /* Convert identifier string into the storage character set. */
          id_length = my_convert(id_buffer, NAME_LEN, to_cs, id_ptr, id_len,
                                 from_cs, &err_cs);
          id_string = id_buffer;
        } else {
          id_string = id_ptr;
          id_length = id_len;
        }

        if (id_length == 0 || err_cs != 0) {
          break;
        }

        if (add_space) {
          digest_output->append(" ", 1);
          add_space = false;
        }

        /* Copy the converted identifier into the digest string. */
        digest_output->append("`", 1);
        if (id_length > 0) {
          digest_output->append(id_string, id_length);
        }
        if (tok == TOK_IDENT_AT)  // No space before @ in "table@query_block".
        {
          digest_output->append("`", 1);
        } else {
          digest_output->append("`", 1);
          add_space = true;
        }
      } break;

      /* All numeric column values are printed with their value. */
      case TOK_BY_NUMERIC_COLUMN: {
        ulonglong value = 0;
        /* Get the next value from the storage buffer. */
        current_byte =
            read_by_numeric_column_value(digest_storage, current_byte, &value);
        if (current_byte > max_digest_length) {
          /* Truncation */
          return;
        }

        if (add_space) {
          digest_output->append(" ", 1);
        }

        char buffer[12];
        snprintf(buffer, sizeof(buffer), "%llu", value);
        digest_output->append(buffer, strlen(buffer));
        add_space = true;
        break;
      }

      /* Everything else is printed as is. */
      default:
        if (add_space) {
          digest_output->append(" ", 1);
          add_space = false;
        }

        int const tok_length = tok_data->m_token_length;

        digest_output->append(tok_data->m_token_string, tok_length);
        if (tok_data->m_append_space) {
          add_space = true;
        }
        break;
    }
  }
}

static inline uint peek_token(const sql_digest_storage *digest, uint index) {
  uint token;
  assert(index + SIZE_OF_A_TOKEN <= digest->m_byte_count);
  assert(digest->m_byte_count <= digest->m_token_array_length);

  token =
      ((digest->m_token_array[index + 1]) << 8) | digest->m_token_array[index];
  return token;
}

/**
  Function to read last two tokens from token array. If an identifier
  is found, do not look for token before that.
*/
static inline void peek_last_two_tokens(
    const sql_digest_storage *digest_storage, uint last_id_index, uint *t1,
    uint *t2) {
  const uint byte_count = digest_storage->m_byte_count;
  uint peek_index = byte_count;

  if (last_id_index + SIZE_OF_A_TOKEN <= peek_index) {
    /* Take last token. */
    peek_index -= SIZE_OF_A_TOKEN;
    *t1 = peek_token(digest_storage, peek_index);

    if (last_id_index + SIZE_OF_A_TOKEN <= peek_index) {
      /* Take 2nd token from last. */
      peek_index -= SIZE_OF_A_TOKEN;
      *t2 = peek_token(digest_storage, peek_index);
    } else {
      *t2 = TOK_UNUSED;
    }
  } else {
    *t1 = TOK_UNUSED;
    *t2 = TOK_UNUSED;
  }
}

/**
  Function to read last three tokens from token array. If an identifier
  is found, do not look for token before that.
*/
static inline void peek_last_three_tokens(
    const sql_digest_storage *digest_storage, uint last_id_index, uint *t1,
    uint *t2, uint *t3) {
  const uint byte_count = digest_storage->m_byte_count;
  uint peek_index = byte_count;

  if (last_id_index + SIZE_OF_A_TOKEN <= peek_index) {
    /* Take last token. */
    peek_index -= SIZE_OF_A_TOKEN;
    *t1 = peek_token(digest_storage, peek_index);

    if (last_id_index + SIZE_OF_A_TOKEN <= peek_index) {
      /* Take 2nd token from last. */
      peek_index -= SIZE_OF_A_TOKEN;
      *t2 = peek_token(digest_storage, peek_index);

      if (last_id_index + SIZE_OF_A_TOKEN <= peek_index) {
        /* Take 3rd token from last. */
        peek_index -= SIZE_OF_A_TOKEN;
        *t3 = peek_token(digest_storage, peek_index);
      } else {
        *t3 = TOK_UNUSED;
      }
    } else {
      *t2 = TOK_UNUSED;
      *t3 = TOK_UNUSED;
    }
  } else {
    *t1 = TOK_UNUSED;
    *t2 = TOK_UNUSED;
    *t3 = TOK_UNUSED;
  }
}

sql_digest_state *digest_add_token(sql_digest_state *state, uint token,
                                   Lexer_yystype *yylval) {
  sql_digest_storage *digest_storage = nullptr;

  digest_storage = &state->m_digest_storage;

  /*
    Stop collecting further tokens if digest storage is full.
  */
  if (digest_storage->m_full) {
    return nullptr;
  }

  /*
    If END token is received,
    keep the state live for further reduces.
  */
  if (token == END_OF_INPUT) {
    return state;
  }

  /*
    Take last_token 2 tokens collected till now. These tokens will be used
    in reduce for normalisation. Make sure not to consider ID tokens in reduce.
  */
  uint last_token;
  uint last_token2;

  switch (token) {
    case NUM:
    case LONG_NUM:
    case ULONGLONG_NUM:
    case DECIMAL_NUM:
    case FLOAT_NUM:
    case BIN_NUM:
    case HEX_NUM: {
      bool found_unary;
      do {
        found_unary = false;
        peek_last_two_tokens(digest_storage, state->m_last_peekable_index,
                             &last_token, &last_token2);

        if ((last_token == '-') || (last_token == '+')) {
          /*
            We need to differentiate:
            - a <unary minus> operator
            - a <unary plus> operator
            from
            - a <binary minus> operator
            - a <binary plus> operator
            to only reduce "a = -1" to "a = ?", and not change "b - 1" to "b ?"

            Binary operators are found inside an expression,
            while unary operators are found at the beginning of an expression,
            or after operators.

            To achieve this, every token that is followed by an <expr>
            expression in the SQL grammar is flagged. See sql/sql_yacc.yy See
            sql/gen_lex_token.cc

            For example,
            "(-1)" is parsed as "(", "-", NUM, ")", and
            lex_token_array["("].m_start_expr is true, so reduction of the "-"
            NUM is done, the result is "(?)".
            "(a-1)" is parsed as "(", ID, "-", NUM, ")", and
            lex_token_array[ID].m_start_expr is false, so the operator is
            binary, no reduction is done, and the result is "(a-?)".
          */
          if (lex_token_array[last_token2].m_start_expr) {
            /*
              REDUCE:
              TOK_GENERIC_VALUE := (UNARY_PLUS | UNARY_MINUS) (NUM | LOG_NUM |
              ... | FLOAT_NUM)

              REDUCE:
              TOK_GENERIC_VALUE := (UNARY_PLUS | UNARY_MINUS) TOK_GENERIC_VALUE
            */
            token = TOK_GENERIC_VALUE;
            digest_storage->m_byte_count -= SIZE_OF_A_TOKEN;
            found_unary = true;
          }
        }
      } while (found_unary);
    }
      /* fall through, for case NULL_SYM below */
      [[fallthrough]];
    case LEX_HOSTNAME:
    case TEXT_STRING:
    case NCHAR_STRING:
    case PARAM_MARKER: {
      /*
        REDUCE:
        TOK_GENERIC_VALUE := BIN_NUM | DECIMAL_NUM | ... | ULONGLONG_NUM
      */
      token = TOK_GENERIC_VALUE;

      peek_last_two_tokens(digest_storage, state->m_last_peekable_index,
                           &last_token, &last_token2);

      if ((last_token2 == TOK_GENERIC_VALUE ||
           last_token2 == TOK_GENERIC_VALUE_LIST) &&
          (last_token == ',')) {
        /*
          REDUCE:
          TOK_GENERIC_VALUE_LIST :=
            TOK_GENERIC_VALUE ',' TOK_GENERIC_VALUE

          REDUCE:
          TOK_GENERIC_VALUE_LIST :=
            TOK_GENERIC_VALUE_LIST ',' TOK_GENERIC_VALUE
        */
        digest_storage->m_byte_count -= 2 * SIZE_OF_A_TOKEN;
        token = TOK_GENERIC_VALUE_LIST;
      }
      /*
        Add this token or the resulting reduce to digest storage.
      */
      store_token(digest_storage, token);
      break;
    }
    case ')': {
      peek_last_two_tokens(digest_storage, state->m_last_peekable_index,
                           &last_token, &last_token2);

      if (last_token == TOK_GENERIC_VALUE && last_token2 == '(') {
        /*
          REDUCE:
          TOK_ROW_SINGLE_VALUE :=
            '(' TOK_GENERIC_VALUE ')'
        */
        digest_storage->m_byte_count -= 2 * SIZE_OF_A_TOKEN;
        token = TOK_ROW_SINGLE_VALUE;

        /* Read last two tokens again */
        peek_last_two_tokens(digest_storage, state->m_last_peekable_index,
                             &last_token, &last_token2);

        if ((last_token2 == TOK_ROW_SINGLE_VALUE ||
             last_token2 == TOK_ROW_SINGLE_VALUE_LIST) &&
            (last_token == ',')) {
          /*
            REDUCE:
            TOK_ROW_SINGLE_VALUE_LIST :=
              TOK_ROW_SINGLE_VALUE ',' TOK_ROW_SINGLE_VALUE

            REDUCE:
            TOK_ROW_SINGLE_VALUE_LIST :=
              TOK_ROW_SINGLE_VALUE_LIST ',' TOK_ROW_SINGLE_VALUE
          */
          digest_storage->m_byte_count -= 2 * SIZE_OF_A_TOKEN;
          token = TOK_ROW_SINGLE_VALUE_LIST;
        } else if (last_token == IN_SYM) {
          /*
            REDUCE:
            TOK_IN_GENERIC_VALUE_EXPRESSION :=
              IN_SYM TOK_ROW_SINGLE_VALUE
          */
          digest_storage->m_byte_count -= SIZE_OF_A_TOKEN;
          token = TOK_IN_GENERIC_VALUE_EXPRESSION;
        }
      } else if (last_token == TOK_GENERIC_VALUE_LIST && last_token2 == '(') {
        /*
          REDUCE:
          TOK_ROW_MULTIPLE_VALUE :=
            '(' TOK_GENERIC_VALUE_LIST ')'
        */
        digest_storage->m_byte_count -= 2 * SIZE_OF_A_TOKEN;
        token = TOK_ROW_MULTIPLE_VALUE;

        /* Read last two tokens again */
        peek_last_two_tokens(digest_storage, state->m_last_peekable_index,
                             &last_token, &last_token2);

        if ((last_token2 == TOK_ROW_MULTIPLE_VALUE ||
             last_token2 == TOK_ROW_MULTIPLE_VALUE_LIST) &&
            (last_token == ',')) {
          /*
            REDUCE:
            TOK_ROW_MULTIPLE_VALUE_LIST :=
              TOK_ROW_MULTIPLE_VALUE ',' TOK_ROW_MULTIPLE_VALUE

            REDUCE:
            TOK_ROW_MULTIPLE_VALUE_LIST :=
              TOK_ROW_MULTIPLE_VALUE_LIST ',' TOK_ROW_MULTIPLE_VALUE
          */
          digest_storage->m_byte_count -= 2 * SIZE_OF_A_TOKEN;
          token = TOK_ROW_MULTIPLE_VALUE_LIST;
        } else if (last_token == IN_SYM) {
          /*
          REDUCE:
          TOK_IN_GENERIC_VALUE_EXPRESSION :=
          IN_SYM TOK_ROW_MULTIPLE_VALUE
          */
          digest_storage->m_byte_count -= SIZE_OF_A_TOKEN;
          token = TOK_IN_GENERIC_VALUE_EXPRESSION;
        }
      }
      /*
        Add this token or the resulting reduce to digest storage.
      */
      store_token(digest_storage, token);
      break;
    }
    case IDENT:
    case IDENT_QUOTED:
    case TOK_IDENT_AT: {
      Lexer_yystype *lex_token = yylval;
      char *yytext = lex_token->lex_str.str;
      const size_t yylen = lex_token->lex_str.length;

      /*
        REDUCE:
          TOK_IDENT := IDENT | IDENT_QUOTED
        The parser gives IDENT or IDENT_TOKEN for the same text,
        depending on the character set used.
        We unify both to always print the same digest text,
        and always have the same digest hash.
      */
      if (token != TOK_IDENT_AT) {
        token = TOK_IDENT;
      }
      /* Add this token and identifier string to digest storage. */
      store_token_identifier(digest_storage, token, yylen, yytext);

      /* Update the index of last identifier found. */
      state->m_last_peekable_index = digest_storage->m_byte_count;
      break;
    }
    case 0: {
      if (digest_storage->m_byte_count < SIZE_OF_A_TOKEN) {
        break;
      }
      unsigned int temp_tok;
      read_token(digest_storage, digest_storage->m_byte_count - SIZE_OF_A_TOKEN,
                 &temp_tok);
      if (temp_tok == ';') {
        digest_storage->m_byte_count -= SIZE_OF_A_TOKEN;
      }
      break;
    }
    default: {
      /* Add this token to digest storage. */
      store_token(digest_storage, token);
      break;
    }
  }

  return state;
}

sql_digest_state *digest_reduce_token(sql_digest_state *state, uint token_left,
                                      uint token_right) {
  sql_digest_storage *digest_storage = nullptr;

  digest_storage = &state->m_digest_storage;

  /*
    Stop collecting further tokens if digest storage is full.
  */
  if (digest_storage->m_full) {
    return nullptr;
  }

  uint last_token;
  uint last_token2;
  uint last_token3;
  uint token_to_push = TOK_UNUSED;

  peek_last_two_tokens(digest_storage, state->m_last_peekable_index,
                       &last_token, &last_token2);

  /*
    There is only one caller of digest_reduce_token(),
    see sql/sql_yacc.yy, rule literal := NULL_SYM.
    REDUCE:
      token_left := token_right
    Used for:
      TOK_GENERIC_VALUE := NULL_SYM
  */

  if (last_token == token_right) {
    /*
      Current stream is like:
        TOKEN_X TOKEN_RIGHT .
      REDUCE to
        TOKEN_X TOKEN_LEFT .
    */
    digest_storage->m_byte_count -= SIZE_OF_A_TOKEN;
    store_token(digest_storage, token_left);
  } else {
    /*
      Current stream is like:
        TOKEN_X TOKEN_RIGHT TOKEN_Y .
      Pop TOKEN_Y
        TOKEN_X TOKEN_RIGHT . TOKEN_Y
      REDUCE to
        TOKEN_X TOKEN_LEFT . TOKEN_Y
    */
    assert(last_token2 == token_right);
    digest_storage->m_byte_count -= 2 * SIZE_OF_A_TOKEN;
    store_token(digest_storage, token_left);
    token_to_push = last_token;
  }

  peek_last_three_tokens(digest_storage, state->m_last_peekable_index,
                         &last_token, &last_token2, &last_token3);

  if ((last_token3 == TOK_GENERIC_VALUE ||
       last_token3 == TOK_GENERIC_VALUE_LIST) &&
      (last_token2 == ',') && (last_token == TOK_GENERIC_VALUE)) {
    /*
      REDUCE:
      TOK_GENERIC_VALUE_LIST :=
        TOK_GENERIC_VALUE ',' TOK_GENERIC_VALUE

      REDUCE:
      TOK_GENERIC_VALUE_LIST :=
        TOK_GENERIC_VALUE_LIST ',' TOK_GENERIC_VALUE
    */
    digest_storage->m_byte_count -= 3 * SIZE_OF_A_TOKEN;
    store_token(digest_storage, TOK_GENERIC_VALUE_LIST);
  }

  if (token_to_push != TOK_UNUSED) {
    /*
      Push TOKEN_Y
    */
    store_token(digest_storage, token_to_push);
  }

  return state;
}

sql_digest_state *digest_adjust_by_numeric_column_token(sql_digest_state *state,
                                                        ulonglong value) {
  sql_digest_storage *digest_storage = nullptr;

  digest_storage = &state->m_digest_storage;

  /*
    Stop collecting further tokens if digest storage is full.
  */
  if (digest_storage->m_full) {
    return nullptr;
  }

  if ((value == 0) || (value > UINT_MAX32)) {
    /*
     * Not a valid column number.
     * Actual limit on number of column is much less,
     * here the limitation is to store value using 4 bytes.
     */
    return state;
  }

  uint last_token;
  uint last_token2;
  uint last_token3;

  peek_last_three_tokens(digest_storage, state->m_last_peekable_index,
                         &last_token, &last_token2, &last_token3);

  /*
    The callers of this code are:
    - sql/sql_yacc.yy, rule "grouping_expr := expr",
    - sql/sql_yacc.yy, rule "order_expr := expr opt_ordering_direction",
    Fix digest for GROUP BY and ORDER BY expressions
    when the expression is a single literal numeric value.
  */

  /* First attempt, without an extra token already in the stream. */

  if (last_token == TOK_GENERIC_VALUE) {
    /*
     * All the tokens that can precede:
     *  - a "grouping_expr" non terminal.
     *  - a "order_expr" non terminal.
     */
    if ((last_token2 == BY) || (last_token2 == '(') || (last_token2 == ',')) {
      /*
        REPLACE:
          TOKEN_X GROUP_SYM BY TOK_GENERIC_VALUE .
          TOKEN_X GROUP_SYM BY ROLLUP_SYM '(' TOK_GENERIC_VALUE .
          TOKEN_X GROUP_SYM BY CUBE_SYM '(' TOK_GENERIC_VALUE .
          TOKEN_X PARTITION_SYM BY TOK_GENERIC_VALUE .
          TOKEN_X ORDER_SYM BY TOK_GENERIC_VALUE .
          TOKEN_X ',' TOK_GENERIC_VALUE .
        WITH respectively:
          TOKEN_X GROUP_SYM BY TOK_BY_NUMERIC_COLUMN value .
          TOKEN_X GROUP_SYM BY ROLLUP_SYM '(' TOK_BY_NUMERIC_COLUMN value .
          TOKEN_X GROUP_SYM BY CUBE_SYM '(' TOK_BY_NUMERIC_COLUMN value .
          TOKEN_X PARTITION_SYM BY TOK_BY_NUMERIC_COLUMN value .
          TOKEN_X ORDER_SYM BY TOK_BY_NUMERIC_COLUMN value .
          TOKEN_X ',' TOK_BY_NUMERIC_COLUMN value .
      */

      /* Remove TOK_GENERIC_VALUE */
      digest_storage->m_byte_count -= SIZE_OF_A_TOKEN;
      /* Add TOK_BY_NUMERIC_COLUMN value */
      store_by_numeric_column_token(digest_storage, value);
      /* Update the index of last variable length token found. */
      state->m_last_peekable_index = digest_storage->m_byte_count;

      return state;
    }
  }

  /* Second attempt, with a tailing TOKEN_Y already in the stream. */

  if (last_token2 == TOK_GENERIC_VALUE) {
    /*
     * All the tokens that can precede:
     *  - a "grouping_expr" non terminal.
     *  - a "order_expr" non terminal.
     */
    if ((last_token3 == BY) || (last_token3 == '(') || (last_token3 == ',')) {
      /* clang-format off */
      /*
        REPLACE:
          TOKEN_X GROUP_SYM BY
            TOK_GENERIC_VALUE TOKEN_Y .
          TOKEN_X GROUP_SYM BY ROLLUP_SYM '('
            TOK_GENERIC_VALUE TOKEN_Y .
          TOKEN_X GROUP_SYM BY CUBE_SYM '('
            TOK_GENERIC_VALUE TOKEN_Y .
          TOKEN_X PARTITION_SYM BY
            TOK_GENERIC_VALUE TOKEN_Y .
          TOKEN_X ORDER_SYM BY
            TOK_GENERIC_VALUE TOKEN_Y .
          TOKEN_X ','
            TOK_GENERIC_VALUE TOKEN_Y .
        WITH respectively:
          TOKEN_X GROUP_SYM BY
            TOK_BY_NUMERIC_COLUMN value TOKEN_Y .
          TOKEN_X GROUP_SYM BY ROLLUP_SYM '('
            TOK_BY_NUMERIC_COLUMN value TOKEN_Y .
          TOKEN_X GROUP_SYM BY CUBE_SYM '('
            TOK_BY_NUMERIC_COLUMN value TOKEN_Y .
          TOKEN_X PARTITION_SYM BY
            TOK_BY_NUMERIC_COLUMN value TOKEN_Y .
          TOKEN_X ORDER_SYM BY
            TOK_BY_NUMERIC_COLUMN value TOKEN_Y .
          TOKEN_X ','
            TOK_BY_NUMERIC_COLUMN value TOKEN_Y .
      */
      /* clang-format on */

      /* Pop TOKEN_Y */
      digest_storage->m_byte_count -= SIZE_OF_A_TOKEN;
      /* Remove TOK_GENERIC_VALUE */
      digest_storage->m_byte_count -= SIZE_OF_A_TOKEN;
      /* Add TOK_BY_NUMERIC_COLUMN value */
      store_by_numeric_column_token(digest_storage, value);
      /* Update the index of last variable length token found. */
      state->m_last_peekable_index = digest_storage->m_byte_count;
      /* Push TOKEN_Y */
      store_token(digest_storage, last_token);

      return state;
    }
  }

  /* Third attempt, CUBE / ROLLUP special case. */

  /*
   * '(' TOK_GENERIC_VALUE ')' can be reduced to TOK_ROW_SINGLE_VALUE,
   * so we need to backtrack even more to restore the correct digest.
   */

  if (last_token == TOK_ROW_SINGLE_VALUE) {
    /*
     * All the tokens that can precede:
     *  - "(group_list)".
     */
    if ((last_token2 == ROLLUP_SYM) || (last_token2 == CUBE_SYM)) {
      /*
        REPLACE:
          TOKEN_X GROUP_SYM BY ROLLUP_SYM
            TOK_ROW_SINGLE_VALUE .
          TOKEN_X GROUP_SYM BY CUBE_SYM
            TOK_ROW_SINGLE_VALUE .
        WITH respectively:
          TOKEN_X GROUP_SYM BY ROLLUP_SYM
            '(' TOK_BY_NUMERIC_COLUMN value ')' .
          TOKEN_X GROUP_SYM BY CUBE_SYM
            '(' TOK_BY_NUMERIC_COLUMN value ')' .
      */

      /* Remove TOK_GENERIC_VALUE_LIST */
      digest_storage->m_byte_count -= SIZE_OF_A_TOKEN;
      /* Restore the '(' eaten by TOK_ROW_SINGLE_VALUE. */
      store_token(digest_storage, '(');
      /* Add TOK_BY_NUMERIC_COLUMN value */
      store_by_numeric_column_token(digest_storage, value);
      /* Update the index of last variable length token found. */
      state->m_last_peekable_index = digest_storage->m_byte_count;
      /* Restore the ')' eaten by TOK_ROW_SINGLE_VALUE. */
      store_token(digest_storage, ')');

      return state;
    }
  }

  /* Fouth attempt, CUBE / ROLLUP special case. */

  if (last_token2 == TOK_ROW_SINGLE_VALUE) {
    /*
     * All the tokens that can precede:
     *  - "(group_list)".
     */
    if ((last_token3 == ROLLUP_SYM) || (last_token3 == CUBE_SYM)) {
      /*
        REPLACE:
          TOKEN_X GROUP_SYM BY ROLLUP_SYM
            TOK_ROW_SINGLE_VALUE TOKEN_Y .
          TOKEN_X GROUP_SYM BY CUBE_SYM
            TOK_ROW_SINGLE_VALUE TOKEN_Y .
        WITH respectively:
          TOKEN_X GROUP_SYM BY ROLLUP_SYM
            '(' TOK_BY_NUMERIC_COLUMN value ')' TOKEN_Y .
          TOKEN_X GROUP_SYM BY CUBE_SYM
            '(' TOK_BY_NUMERIC_COLUMN value ')' TOKEN_Y .
      */

      /* Pop TOKEN_Y */
      digest_storage->m_byte_count -= SIZE_OF_A_TOKEN;
      /* Remove TOK_GENERIC_VALUE_LIST */
      digest_storage->m_byte_count -= SIZE_OF_A_TOKEN;
      /* Restore the '(' eaten by TOK_ROW_SINGLE_VALUE. */
      store_token(digest_storage, '(');
      /* Add TOK_BY_NUMERIC_COLUMN value */
      store_by_numeric_column_token(digest_storage, value);
      /* Update the index of last variable length token found. */
      state->m_last_peekable_index = digest_storage->m_byte_count;
      /* Restore the ')' eaten by TOK_ROW_SINGLE_VALUE. */
      store_token(digest_storage, ')');
      /* Push TOKEN_Y */
      store_token(digest_storage, last_token);

      return state;
    }
  }

  return state;
}

void Digest_fold_context::clear() {
  m_idents.clear();
  m_idents.shrink_to_fit();
  m_allocation_failed = false;
}

void digest_begin_case_folding(sql_digest_state *state,
                               Digest_fold_context *ctx,
                               const CHARSET_INFO *cs) {
  if (ctx == nullptr || state->m_digest_storage.m_token_array_length == 0)
    return;
#ifndef NDEBUG
  assert(!ctx->m_in_use);
  assert(ctx->m_idents.empty());
  ctx->m_in_use = true;
#endif
  ctx->m_client_charset = cs;
  state->m_fold = ctx;
}

namespace {

// The high bit in a candidate's token offset marks a validated ASCII name.
constexpr uint32_t ASCII_IDENT = uint32_t{1} << 31;
static_assert(MAX_DIGEST_STORAGE_SIZE < ASCII_IDENT);

enum class Ident_fold { NONE, ASCII, WITH_CHARSET };

/**
  Locate an identifier name in the digest token array.

  Callers pass the offset of a complete identifier token. Token reductions
  do not move stored identifiers, so the offset remains valid.

  @param storage      digest storage containing the token
  @param token_offset byte offset of the identifier token
  @param[out] len     length of the name in bytes

  @return Pointer to the name bytes in the token array.
*/
unsigned char *ident_name(sql_digest_storage *storage, size_t token_offset,
                          size_t *len) {
  const size_t len_offset = token_offset + SIZE_OF_A_TOKEN;
  assert(len_offset + SIZE_OF_A_TOKEN <= storage->m_byte_count);
  const unsigned char *len_ptr = &storage->m_token_array[len_offset];
  *len = len_ptr[0] | (len_ptr[1] << 8);
  const size_t name_offset = len_offset + SIZE_OF_A_TOKEN;
  assert(name_offset + *len <= storage->m_byte_count);
  return &storage->m_token_array[name_offset];
}

constexpr ulonglong ascii_byte_ones = 0x0101010101010101ULL;
constexpr ulonglong ascii_high_bits = 0x80 * ascii_byte_ones;

/**
  Find uppercase ASCII bytes in a word containing only ASCII bytes.

  @param word eight ASCII bytes

  @return The high bit set in each byte in ['A', 'Z'].
*/
inline ulonglong ascii_uppercase_bits(ulonglong word) {
  // Neither addition carries between bytes. The high bits differ exactly
  // for bytes in ['A', 'Z'].
  return ((word + (0x80 - 'A') * ascii_byte_ones) ^
          (word + (0x7f - 'Z') * ascii_byte_ones)) &
         ascii_high_bits;
}

/**
  Fold a stored identifier already validated as entirely ASCII.

  In a single-thread wide JOIN benchmark with 1 MiB digest buffers, this
  fast path cut digest finalization CPU time from 237 to 189 us per query
  compared with the charset-aware folding path.

  @param[in,out] name identifier bytes
  @param len          length of the name in bytes
*/
void fold_ascii_ident(unsigned char *name, size_t len) {
  if (len < 8) {
    for (size_t i = 0; i < len; ++i) {
      const unsigned char c = name[i];
      if (c >= 'A' && c <= 'Z') name[i] = c + ('a' - 'A');
    }
    return;
  }
  unsigned char *const last = name + len - 8;
  for (; name < last; name += 8) {
    const ulonglong word = uint8korr(name);
    int8store(name, word | (ascii_uppercase_bits(word) >> 2));
  }
  // The last word may overlap the preceding one. Folding twice is harmless.
  const ulonglong word = uint8korr(last);
  int8store(last, word | (ascii_uppercase_bits(word) >> 2));
}

/**
  Detect or fold ASCII uppercase letters in an identifier.

  In ASCII-compatible parser character sets, skip whole multibyte characters
  because a trailing byte can look like an ASCII letter. For other character
  sets, decode each character and fold only if the lowercase letter has the
  same encoded length. Folding in place requires a well-formed name.

  @tparam apply       whether to fold letters in place
  @param cs           character set of the name
  @param[in,out] name identifier bytes, modified only if @p apply is true
  @param len          length of the name in bytes

  @retval Ident_fold::NONE    malformed name or no foldable uppercase letters
  @retval Ident_fold::ASCII   foldable name with only ASCII bytes in an
                               ASCII-compatible character set
  @retval Ident_fold::WITH_CHARSET needs charset-aware folding
*/
template <bool apply>
Ident_fold fold_ascii_letters(const CHARSET_INFO *cs, unsigned char *name,
                              size_t len) {
  bool upper = false;
  unsigned char *p = name;
  const unsigned char *end = name + len;

  if (!my_charset_is_ascii_based(cs)) {
    // The filename character set has the widest encoding in MySQL.
    unsigned char lower[FILENAME_CHARSET_MBMAXLEN];
    for (; p < end;) {
      my_wc_t wc;
      const int step = cs->cset->mb_wc(cs, &wc, p, end);
      if (step <= 0) return Ident_fold::NONE;
      if (wc >= 'A' && wc <= 'Z' && step <= FILENAME_CHARSET_MBMAXLEN) {
        const int written =
            cs->cset->wc_mb(cs, wc + ('a' - 'A'), lower, lower + step);
        if (written == step) {
          upper = true;
          if constexpr (apply) memcpy(p, lower, written);
        }
      }
      p += step;
    }
    return upper ? Ident_fold::WITH_CHARSET : Ident_fold::NONE;
  }

  for (; end - p >= 8; p += 8) {
    const ulonglong word = uint8korr(p);
    if (word & ascii_high_bits) break;
    const ulonglong uppercase = ascii_uppercase_bits(word);
    if constexpr (apply) int8store(p, word | (uppercase >> 2));
    upper |= uppercase != 0;
  }
  bool ascii = true;
  for (; p < end;) {
    const unsigned char c = *p;
    if (c >= 0x80) {
      ascii = false;
      my_wc_t wc;
      const int step = cs->cset->mb_wc(cs, &wc, p, end);
      if (step <= 0) return Ident_fold::NONE;
      p += step;
    } else {
      if (c >= 'A' && c <= 'Z') {
        upper = true;
        if constexpr (apply) *p = c + ('a' - 'A');
      }
      ++p;
    }
  }
  if (!upper) return Ident_fold::NONE;
  return ascii ? Ident_fold::ASCII : Ident_fold::WITH_CHARSET;
}

/**
  Select the character set of a stored identifier.

  @param ctx       folding context with the client character set
  @param converted whether the hint scanner converted the name

  @return The system character set for converted names, or the client
          character set otherwise.
*/
const CHARSET_INFO *ident_charset(const Digest_fold_context &ctx,
                                  bool converted) {
  return converted ? &my_charset_utf8mb3_general_ci : ctx.m_client_charset;
}

/**
  Check whether a digest token is followed by a name length and name bytes.

  @c TOK_IDENT represents both @c IDENT and @c IDENT_QUOTED.
  @c TOK_IDENT_AT represents the table in the hint syntax table\@query_block.

  @param tok token number read from the digest

  @retval true  the token is @c TOK_IDENT or @c TOK_IDENT_AT
  @retval false the token does not carry a name
*/
[[maybe_unused]] bool is_stored_ident(uint tok) {
  return tok == TOK_IDENT || tok == TOK_IDENT_AT;
}

}  // namespace

uint32_t digest_register_ident(sql_digest_state *state, const char *raw_start,
                               size_t offset, bool hint, bool converted) {
  Digest_fold_context *ctx = state->m_fold;
  if (ctx == nullptr || ctx->m_allocation_failed) return 0;
  sql_digest_storage *storage = &state->m_digest_storage;
  assert(storage->m_byte_count >= offset + 2 * SIZE_OF_A_TOKEN);
  uint tok;
  read_token(storage, static_cast<uint>(offset), &tok);
  assert(is_stored_ident(tok));
  size_t len;
  unsigned char *name = ident_name(storage, offset, &len);
  const auto fold =
      fold_ascii_letters<false>(ident_charset(*ctx, converted), name, len);
  if (fold == Ident_fold::NONE) {
    /*
      A name with no ASCII uppercase letters needs no folding decision.
      Leave it out of the candidate list, as with malformed names.
    */
    return 0;
  }
  assert(offset < ASCII_IDENT);
  const uint32_t tagged_offset = static_cast<uint32_t>(offset) |
                                 (fold == Ident_fold::ASCII ? ASCII_IDENT : 0);
  auto &idents = ctx->m_idents;
  assert(idents.empty() || idents.back().raw_start < raw_start);
  if (DBUG_EVALUATE_IF("digest_fold_index_oom",
                       idents.size() == idents.capacity(), false) ||
      idents.emplace_back_with_flags(MYF(0), raw_start, tagged_offset, false,
                                     hint, converted)) {
    ctx->m_allocation_failed = true;
    return 0;
  }
  return static_cast<uint32_t>(idents.size());
}

void digest_mark_hint_ident(sql_digest_state *state, uint32_t index) {
  if (index == 0) return;
  auto *ctx = state->m_fold;
  assert(ctx != nullptr && index <= ctx->m_idents.size());
  auto &id = ctx->m_idents[index - 1];
  assert(id.hint);
  id.fold = true;
}

void digest_mark_idents(sql_digest_state *state, const char *start,
                        const char *end, bool fold) {
  auto *ctx = state->m_fold;
  if (ctx == nullptr || ctx->m_allocation_failed || ctx->m_idents.empty() ||
      start == end)
    return;
  const std::less<const char *> less;
  auto *first = ctx->m_idents.begin();
  auto *last = ctx->m_idents.end() - 1;
  if (less(last->raw_start, start)) return;
  // Most grammar actions refer to the latest name or one before lookahead.
  auto *id = last;
  if (id != first && !less(id[-1].raw_start, start)) {
    id = std::lower_bound(
        first, id, start,
        [&less](const Digest_fold_context::Ident &entry, const char *pos) {
          return less(entry.raw_start, pos);
        });
  }
  for (; id <= last && less(id->raw_start, end); ++id) {
    if (!id->hint || !fold) id->fold = fold;
  }
}

void digest_end_case_folding(sql_digest_state *state, bool keep) {
  Digest_fold_context *ctx = state->m_fold;
  if (ctx == nullptr) return;
  if (keep && !ctx->m_allocation_failed) {
    for (const auto &id : ctx->m_idents) {
      if (!id.fold) continue;
      const uint32_t offset = id.token_offset & ~ASCII_IDENT;
      uint tok;
      read_token(&state->m_digest_storage, offset, &tok);
      assert(is_stored_ident(tok));
      size_t len;
      unsigned char *name = ident_name(&state->m_digest_storage, offset, &len);
      if (id.token_offset & ASCII_IDENT) {
        fold_ascii_ident(name, len);
      } else {
        fold_ascii_letters<true>(ident_charset(*ctx, id.converted), name, len);
      }
    }
  }
#ifndef NDEBUG
  ctx->m_in_use = false;
#endif
  ctx->clear();
  state->m_fold = nullptr;
}

void sql_digest_storage::prefix_and_copy(uint prefix_token,
                                         const sql_digest_storage *from) {
  reset();

  if (m_token_array_length < SIZE_OF_A_TOKEN) {
    return;
  }

  store_token(this, prefix_token);

  const size_t byte_count_copy =
      m_token_array_length - SIZE_OF_A_TOKEN < from->m_byte_count
          ? m_token_array_length - SIZE_OF_A_TOKEN
          : from->m_byte_count;

  if (byte_count_copy > 0) {
    m_byte_count += byte_count_copy;
    m_charset_number = from->m_charset_number;
    memcpy(m_token_array + SIZE_OF_A_TOKEN, from->m_token_array,
           byte_count_copy);
    compute_digest_hash(this, m_hash);
  }
}
