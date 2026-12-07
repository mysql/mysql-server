# Uniqueness: both proposals resolve to a visible PK, but SQL must emit it once.
# Unlike the payload-refresh case, this also applies to Google's implementation.
--source suite/innodb_vector/include/ann_cross_list_setup.inc
UPDATE ann_cross_list SET v=TO_VECTOR('[999,0,0]') WHERE id=12;
--echo # Own vector update leaves exactly one visible target in the base table
SELECT COUNT(*) AS base_rows,SUM(id=12) AS target_rows FROM ann_cross_list;
EXPLAIN FORMAT=JSON INTO @plan
  SELECT COUNT(*),COUNT(DISTINCT id),SUM(id=12) FROM
    (SELECT id FROM ann_cross_list FORCE INDEX(vi)
     ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 50 ROWS ONLY) hits;
--let $assert_text=The duplicate check must still execute ANN after the own update
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
--echo # Cross-list proposals for the same visible PK consume only one LIMIT slot
SELECT COUNT(*) AS returned_rows,COUNT(DISTINCT id) AS unique_pks,
       SUM(id=12) AS target_copies FROM
  (SELECT id FROM ann_cross_list FORCE INDEX(vi)
   ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 50 ROWS ONLY) hits;
ROLLBACK;
--disconnect reader
--disconnect writer
--connection default
DROP TABLE ann_cross_list;
--enable_query_log
