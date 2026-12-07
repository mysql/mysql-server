# Vector indexes must reject transport before changing the table. Transporting
# ordinary rows and recreating their vector index remains supported.
--disable_query_log
CREATE TABLE t_transport(id INT PRIMARY KEY, v VECTOR(3) NOT NULL) ENGINE=InnoDB;
INSERT INTO t_transport VALUES (1,TO_VECTOR('[1,0,0]')),
 (2,TO_VECTOR('[2,0,0]')),(3,TO_VECTOR('[3,0,0]')),(4,TO_VECTOR('[4,0,0]'));
# IVF_AUX_TABLE requires at least 1000 training rows.
if ($training_padding)
{
  INSERT INTO t_transport WITH RECURSIVE seq(n) AS
    (SELECT 100 UNION ALL SELECT n+1 FROM seq WHERE n<1099)
    SELECT n,TO_VECTOR('[9,9,9]') FROM seq;
}
--let $original_count= `SELECT COUNT(*) FROM t_transport`
--let $original_sum= `SELECT SUM(id) FROM t_transport`
eval CREATE VECTOR INDEX vi ON t_transport(v) USING $vector_backend(lists=4,encoding=sq8);
SET vector_search_probes=4;
--disable_result_log
--error ER_NOT_SUPPORTED_YET
ALTER TABLE t_transport DISCARD TABLESPACE;
--error ER_NOT_SUPPORTED_YET
ALTER TABLE t_transport IMPORT TABLESPACE;
--enable_result_log
--let $assert_text= Rejected transport preserves all base rows
--let $assert_cond= `SELECT COUNT(*)=$original_count AND SUM(id)=$original_sum FROM t_transport`
--source include/assert.inc
INSERT INTO t_transport VALUES(5,TO_VECTOR('[0,0,0]'));
UPDATE t_transport SET v=TO_VECTOR('[2,2,0]') WHERE id=2;
DELETE FROM t_transport WHERE id=4;
--let $check_status= query_get_value(CHECK TABLE t_transport, Msg_text, 1)
--let $assert_text= Rejected transport leaves vector maintenance healthy
--let $assert_cond= "$check_status" = "OK"
--source include/assert.inc
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM t_transport FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[0,0,0]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
--let $assert_text= Rejected transport retains the ANN access path
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
SELECT id FROM t_transport FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[0,0,0]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;

DROP INDEX vi ON t_transport;
--let $datadir= `SELECT @@datadir`
FLUSH TABLES t_transport FOR EXPORT;
--copy_file $datadir/test/t_transport.ibd $MYSQLTEST_VARDIR/tmp/t_transport.ibd
--copy_file $datadir/test/t_transport.cfg $MYSQLTEST_VARDIR/tmp/t_transport.cfg
UNLOCK TABLES;
ALTER TABLE t_transport DISCARD TABLESPACE;
--copy_file $MYSQLTEST_VARDIR/tmp/t_transport.ibd $datadir/test/t_transport.ibd
--copy_file $MYSQLTEST_VARDIR/tmp/t_transport.cfg $datadir/test/t_transport.cfg
ALTER TABLE t_transport IMPORT TABLESPACE;
eval CREATE VECTOR INDEX vi ON t_transport(v) USING $vector_backend(lists=4,encoding=sq8);
--let $check_status= query_get_value(CHECK TABLE t_transport, Msg_text, 1)
--let $assert_text= Transport without vector indexes allows rebuilding them
--let $assert_cond= "$check_status" = "OK"
--source include/assert.inc
--let $assert_text= Ordinary transport preserves the modified rows
--let $assert_cond= `SELECT COUNT(*)=$original_count AND SUM(id)=$original_sum+1 FROM t_transport`
--source include/assert.inc
SELECT id FROM t_transport FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[0,0,0]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
DROP TABLE t_transport;
--remove_file $MYSQLTEST_VARDIR/tmp/t_transport.ibd
--remove_file $MYSQLTEST_VARDIR/tmp/t_transport.cfg
--enable_query_log

