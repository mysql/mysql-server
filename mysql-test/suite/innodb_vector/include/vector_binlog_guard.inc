# Common vector logging contract, exercised through IVF_AUX_TABLE.
# Caller supplies $guard_backend. Test actual row events as well as SQL errors.
--source include/have_log_bin.inc
--disable_query_log
--disable_result_log
SET @guard_saved_format=@@SESSION.binlog_format;
SET @guard_saved_isolation=@@SESSION.transaction_isolation;
SET SESSION transaction_isolation='REPEATABLE-READ';
--disable_warnings
SET SESSION binlog_format=ROW;
--enable_warnings
CREATE TABLE guard_digits(n INT PRIMARY KEY);
INSERT INTO guard_digits VALUES(0),(1),(2),(3),(4),(5),(6),(7),(8),(9);
CREATE TABLE guard_vectors(id INT PRIMARY KEY,x INT,v VECTOR(3));
INSERT INTO guard_vectors SELECT n+1,0,STRING_TO_VECTOR(CONCAT('[',n+1,',2,3]')) FROM (SELECT a.n+10*b.n+100*c.n n FROM guard_digits a,guard_digits b,guard_digits c) s;
DROP TABLE guard_digits;
CREATE VECTOR INDEX guard_index ON guard_vectors(v) USING IVF_AUX_TABLE(distance=EUCLIDEAN,lists=2);
# Vector maintenance follows ordinary InnoDB logging decisions. Deterministic
# DML is permitted in both formats at REPEATABLE READ, including vector/PK
# updates and rollback. Actual replica replay is covered by
# rpl_gtid.vector_replication_formats.
--let $guard_round=2
while ($guard_round)
{
  --disable_warnings
  if ($guard_round == 2)
  {
    SET SESSION binlog_format=STATEMENT;
  }
  if ($guard_round == 1)
  {
    SET SESSION binlog_format=MIXED;
  }
  --enable_warnings
  START TRANSACTION;
  INSERT INTO guard_vectors VALUES(1001,0,STRING_TO_VECTOR('[1,2,3]'));
  UPDATE guard_vectors SET x=1 WHERE id=1;
  UPDATE guard_vectors SET v=STRING_TO_VECTOR('[9,8,7]') WHERE id=1;
  UPDATE guard_vectors SET id=2002 WHERE id=2;
  DELETE FROM guard_vectors WHERE id=3;
  --let $assert_text=Statement and MIXED mutations update the intended base rows
  --let $assert_cond=`SELECT COUNT(*)=1000 AND SUM(id=1001)=1 AND SUM(id=2002)=1 AND SUM(id IN (2,3))=0 AND SUM(id=1 AND x=1 AND HEX(v)=HEX(STRING_TO_VECTOR('[9,8,7]')))=1 FROM guard_vectors`
  --source include/assert.inc
  ROLLBACK;
  --let $assert_text=Rollback restores every base row after vector and primary-key mutations
  --let $assert_cond=`SELECT COUNT(*)=1000 AND SUM(id BETWEEN 1 AND 1000)=1000 AND SUM(x<>0)=0 AND SUM(HEX(v)<>HEX(STRING_TO_VECTOR(CONCAT('[',id,',2,3]'))))=0 FROM guard_vectors`
  --source include/assert.inc
  --let $guard_check=query_get_value(CHECK TABLE guard_vectors,Msg_text,1)
  --let $assert_text=Rollback preserves vector storage consistency in both formats
  --let $assert_cond=`SELECT '$guard_check'='OK'`
  --source include/assert.inc
  --dec $guard_round
}
# The ordinary isolation-level restriction still applies with vector indexes.
--disable_warnings
SET SESSION binlog_format=STATEMENT;
--enable_warnings
SET SESSION transaction_isolation='READ-COMMITTED';
--error ER_BINLOG_STMT_MODE_AND_ROW_ENGINE
INSERT INTO guard_vectors VALUES(1001,0,STRING_TO_VECTOR('[1,2,3]'));
SET SESSION transaction_isolation='REPEATABLE-READ';
# Isolate the six committed ROW mutations from the preceding rollback cases.
FLUSH BINARY LOGS;
--let $guard_binlog=query_get_value(SHOW BINARY LOG STATUS,File,1)
--let $guard_datadir=`SELECT @@datadir`
--disable_warnings
SET SESSION binlog_format=MIXED;
--enable_warnings
# An unsafe expression now reaches ordinary MIXED automatic ROW selection.
INSERT INTO guard_vectors VALUES(1001,LENGTH(UUID()),STRING_TO_VECTOR('[1,2,3]'));
--disable_warnings
SET SESSION binlog_format=ROW;
--enable_warnings
UPDATE guard_vectors SET x=1 WHERE id=1;
UPDATE guard_vectors SET v=NULL WHERE id=1;
UPDATE guard_vectors SET id=2002 WHERE id=2;
DELETE FROM guard_vectors WHERE id=3;
INSERT INTO guard_vectors VALUES(1002,2,STRING_TO_VECTOR('[2,3,4]'));
--let $assert_text=Row logging permits scalar vector primary-key delete and insert mutations
--let $assert_cond=`SELECT COUNT(*)=1001 AND SUM(id=1001 AND x=36)=1 AND SUM(id=1 AND x=1 AND v IS NULL)=1 AND SUM(id=2002)=1 AND SUM(id IN (2,3))=0 AND SUM(id=1002 AND x=2)=1 FROM guard_vectors`
--source include/assert.inc
--let $guard_check=query_get_value(CHECK TABLE guard_vectors,Msg_text,1)
--let $assert_text=Both base and vector storage remain structurally consistent
--let $assert_cond=`SELECT '$guard_check'='OK'`
--source include/assert.inc
DROP INDEX guard_index ON guard_vectors;
--disable_warnings
SET SESSION binlog_format=STATEMENT;
--enable_warnings
INSERT INTO guard_vectors VALUES(1003,3,STRING_TO_VECTOR('[3,4,5]'));
DROP TABLE guard_vectors;
FLUSH BINARY LOGS;
--exec $MYSQL_BINLOG -v -v $guard_datadir/$guard_binlog > $MYSQLTEST_VARDIR/log/vector-guard-binlog-$guard_backend.txt
--let $assert_file=$MYSQLTEST_VARDIR/log/vector-guard-binlog-$guard_backend.txt
--let $assert_text=Only the six successful row-logged mutations have base table map events
--let $assert_select=Table_map: `test`.`guard_vectors`
--let $assert_count=6
--source include/assert_grep.inc
--let $assert_file=$MYSQLTEST_VARDIR/log/vector-guard-binlog-$guard_backend.txt
--let $assert_text=Auxiliary vector tables are not binlogged independently
--let $assert_select=Table_map: .*vector_index_
--let $assert_count=0
--source include/assert_grep.inc
--disable_warnings
SET SESSION binlog_format=@guard_saved_format;
SET SESSION transaction_isolation=@guard_saved_isolation;
--enable_warnings
--enable_result_log
--enable_query_log
--echo Vector index binlog guard and row events verified
