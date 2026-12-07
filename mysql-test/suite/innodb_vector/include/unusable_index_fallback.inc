# Google's PR759 fallback regression, using a genuinely unusable index:
# the read view predates its creation. No injected error or disabled assertion.
--disable_query_log
--disable_result_log
CREATE TABLE t(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO t VALUES (1,TO_VECTOR('[0,0,0]')),(2,TO_VECTOR('[10,0,0]')),
                     (3,TO_VECTOR('[20,0,0]')),(4,TO_VECTOR('[30,0,0]'));
if ($is_tab)
{
 # Meet TAB's minimum training population without changing the expected top K.
 INSERT INTO t WITH RECURSIVE n(i) AS
  (SELECT 1001 UNION ALL SELECT i+1 FROM n WHERE i<2000)
  SELECT i,TO_VECTOR('[0,100,0]') FROM n;
}
--connect(reader,localhost,root,,test)
SET SESSION transaction_isolation='REPEATABLE-READ';
START TRANSACTION WITH CONSISTENT SNAPSHOT;
--connection default
UPDATE t SET v=TO_VECTOR('[100,0,0]') WHERE id=2;
eval CREATE VECTOR INDEX vi ON t(v) USING $backend(distance=EUCLIDEAN,lists=4,encoding=SQ8);
--connection reader
SET vector_search_parallel=OFF,vector_search_probes=4;
--let $iterative=0
while ($iterative <= 1)
{
 eval SET vector_search_max_expansion_postings=$iterative;
 EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM t FORCE INDEX(vi)
  WHERE id%2=0 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[0,0,0]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 2 ROWS ONLY;
 --let $assert_text=An index newer than the snapshot must retain the base scan
 --let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NULL`
 --source include/assert.inc
 SELECT GROUP_CONCAT(CONCAT(id,':',ROUND(d)) ORDER BY id) INTO @actual FROM
  (SELECT id,VECTOR_DISTANCE(v,TO_VECTOR('[0,0,0]'),EUCLIDEAN) d FROM t FORCE INDEX(vi)
   WHERE id%2=0 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[0,0,0]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 2 ROWS ONLY) hits;
 --let $assert_text=Fallback returns every qualifying historical row
 --let $assert_cond= `SELECT @actual='2:10,4:30'`
 --source include/assert.inc
 SELECT GROUP_CONCAT(CONCAT(id,':',ROUND(d)) ORDER BY id) INTO @actual FROM
  (SELECT id,VECTOR_DISTANCE(v,TO_VECTOR('[0,0,0]'),EUCLIDEAN) d FROM t FORCE INDEX(vi)
   WHERE id BETWEEN 2 AND 3 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[0,0,0]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 2 ROWS ONLY) hits;
 --let $assert_text=Range-filtered fallback also retains every historical row
 --let $assert_cond= `SELECT @actual='2:10,3:20'`
 --source include/assert.inc
 --inc $iterative
}
COMMIT;
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM t FORCE INDEX(vi)
 WHERE id%2=0 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[0,0,0]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 2 ROWS ONLY;
--let $assert_text=Closing the old snapshot makes the new index usable
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
--disconnect reader
--connection default
DROP TABLE t;
--enable_result_log
--enable_query_log
--echo Unusable ANN indexes retain complete historical fallback results.
