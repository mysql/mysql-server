# Visibility: old postings must not resurrect a PK hidden by our own write.
--source suite/innodb_vector/include/ann_cross_list_setup.inc
SAVEPOINT before_own_write;
UPDATE ann_cross_list SET id=2057 WHERE id=12;
--echo # Own PK change: the old PK is absent and the new PK appears once
SELECT COUNT(*) AS returned_rows,SUM(id=12) AS old_pk_copies,
       SUM(id=2057) AS new_pk_copies FROM
  (SELECT id FROM ann_cross_list FORCE INDEX(vi)
   ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 50 ROWS ONLY) hits;
ROLLBACK TO SAVEPOINT before_own_write;
DELETE FROM ann_cross_list WHERE id=12;
--echo # Own DELETE: neither PK may be reported
SELECT COUNT(*) AS returned_rows,SUM(id=12) AS old_pk_copies,
       SUM(id=2057) AS new_pk_copies FROM
  (SELECT id FROM ann_cross_list FORCE INDEX(vi)
   ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 50 ROWS ONLY) hits;
ROLLBACK;
--disconnect reader
--disconnect writer
--connection default
DROP TABLE ann_cross_list;
--enable_query_log
