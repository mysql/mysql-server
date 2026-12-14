/* Copyright (c) 2023, 2026, Oracle and/or its affiliates.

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

#ifndef THREAD_CONDITION_GUARD_H_INCLUDED
#define THREAD_CONDITION_GUARD_H_INCLUDED

#include "sql/sql_class.h"

namespace raii {

/**
  Lock a condition mutex and register the wait with a session, if present.
  On destruction, unlock the mutex before clearing the condition registration
  and restoring the previous stage, as required by THD::exit_cond().
*/
class Thread_condition_guard {
 public:
  /**
    Begin a condition wait.

    @param thd       Waiting session, or nullptr
    @param cond      Condition variable to register
    @param mutex     Mutex associated with the condition
    @param stage     Wait stage, or nullptr
    @param function  Caller's function name
    @param file      Caller's source file
    @param line      Caller's source line
  */
  Thread_condition_guard(THD *thd, mysql_cond_t *cond, mysql_mutex_t *mutex,
                         const PSI_stage_info *stage, const char *function,
                         const char *file, int line)
      : m_thd(thd),
        m_mutex(mutex),
        m_function(function),
        m_file(file),
        m_line(line) {
    mysql_mutex_lock(m_mutex);
    if (m_thd)
      m_thd->enter_cond(cond, m_mutex, stage, &m_old_stage, m_function, m_file,
                        m_line);
  }

  Thread_condition_guard(const Thread_condition_guard &) = delete;
  Thread_condition_guard &operator=(const Thread_condition_guard &) = delete;

  ~Thread_condition_guard() {
    mysql_mutex_unlock(m_mutex);
    if (m_thd) m_thd->exit_cond(&m_old_stage, m_function, m_file, m_line);
  }

 private:
  THD *m_thd;
  mysql_mutex_t *m_mutex;
  const char *m_function;
  const char *m_file;
  int m_line;
  PSI_stage_info m_old_stage;
};

// NOLINTBEGIN(cppcoreguidelines-macro-usage)
/** Create a named condition guard, recording the call site. */
#define NAMED_THD_COND_GUARD(name, thd, cond, mutex, stage)       \
  raii::Thread_condition_guard name {                             \
    (thd), (cond), (mutex), (stage), __func__, __FILE__, __LINE__ \
  }
// NOLINTEND(cppcoreguidelines-macro-usage)

}  // namespace raii

#endif  // THREAD_CONDITION_GUARD_H_INCLUDED
