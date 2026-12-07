/* Copyright (c) 2026, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is designed to work with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have either included with
   the program or referenced in this file.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#ifndef buf0debug_h
#define buf0debug_h
#include "univ.i"
#if defined(UNIV_DEBUG) && !defined(UNIV_HOTBACKUP)
class page_id_t;
/** Per-submitting-thread read observer. Called only after a real buffer read
has been initialized, never for a buffer hit. Callbacks must not allocate, wait
or acquire latches. Nested observers restore their predecessor on destruction.
*/
class buf_debug_read_observer {
 public:
  using callback = void (*)(void *, const page_id_t &);
  buf_debug_read_observer(callback fn, void *context);
  ~buf_debug_read_observer();
  buf_debug_read_observer(const buf_debug_read_observer &) = delete;
  buf_debug_read_observer &operator=(const buf_debug_read_observer &) = delete;
  static void note(const page_id_t &id);

 private:
  callback m_fn;
  void *m_context;
  buf_debug_read_observer *m_previous;
  static thread_local buf_debug_read_observer *current;
};
/** Test-only singleton gate for one real native read completion. Arm before
submitting a cold page; the test must guarantee submission. No page/vector latch
may be held by callers. Completion pauses before clearing BUF_IO_READ, without
holding buffer-pool mutexes. A 60-second failure bound prevents silent hangs. */
void buf_debug_read_gate_arm(const page_id_t &id);
/** Wait until completion is held; return the selected page identity. */
page_id_t buf_debug_read_gate_wait();
/** Check the selected page is still IO_READ and has native space ownership.
Optionally require no logical buffer fixes (e.g. after cursor cancellation). */
void buf_debug_read_gate_assert(bool unfixed);
/** Release the held completion and wait for the gate to disarm. The native
completion itself may still be running after this function returns. */
void buf_debug_read_gate_release();
#endif
#endif
