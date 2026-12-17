# ==== Purpose ====
#
# Commit one transaction in each of four sessions as one
# binlog_parallel_flush group, the session with gtid_next $gtid_next_1
# being the leader.
#
# ==== Usage ====
#
# --let $gtid_next_1 = AUTOMATIC:tag
# --let $gtid_next_2 = AUTOMATIC
# --let $gtid_next_3 = <uuid>:tag:<gno>
# --let $gtid_next_4 = ...
# --source suite/binlog/include/binlog_parallel_flush_one_group.inc

--disable_query_log
--connect (pf_con1, localhost, root,,)
--eval SET gtid_next = '$gtid_next_1'
SET DEBUG_SYNC = 'waiting_in_the_middle_of_flush_stage SIGNAL leader_in WAIT_FOR go';
--send INSERT INTO t1 (s) VALUES (1)
--connection default
SET DEBUG_SYNC = 'now WAIT_FOR leader_in';
--connect (pf_con2, localhost, root,,)
--eval SET gtid_next = '$gtid_next_2'
--send INSERT INTO t1 (s) VALUES (2)
--connect (pf_con3, localhost, root,,)
--eval SET gtid_next = '$gtid_next_3'
--send INSERT INTO t1 (s) VALUES (3)
--connect (pf_con4, localhost, root,,)
--eval SET gtid_next = '$gtid_next_4'
--send INSERT INTO t1 (s) VALUES (4)
--connection default
# The leader at its sync point and the followers in its queue.
--let $wait_condition = SELECT COUNT(*) = 4 FROM performance_schema.threads WHERE PROCESSLIST_INFO LIKE 'INSERT INTO t1 (s) VALUES (%' AND PROCESSLIST_STATE = 'waiting for handler commit'
--source include/wait_condition.inc
SET DEBUG_SYNC = 'now SIGNAL go';
--let $pf_s = 1
while ($pf_s <= 4)
{
  --connection pf_con$pf_s
  --reap
  --disconnect pf_con$pf_s
  --inc $pf_s
}
--connection default
--enable_query_log
