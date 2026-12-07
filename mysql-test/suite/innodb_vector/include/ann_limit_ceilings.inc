# Startup ceilings constrain effective scans as well as assignments.
--let $_ann_ceilings_result_log= $ENABLE_RESULT_LOG
SET cte_max_recursion_depth=3100;
CREATE TABLE ceiling_docs(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO ceiling_docs WITH RECURSIVE seq(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM seq WHERE i<3000)
 SELECT i,TO_VECTOR(CONCAT('[',i,',0,0]')) FROM seq;
eval CREATE VECTOR INDEX vi ON ceiling_docs(v)
 USING $capacity_backend(distance=EUCLIDEAN,lists=3);
connect (ceiling_keeper,localhost,root,,test);
START TRANSACTION WITH CONSISTENT SNAPSHOT;
SELECT COUNT(*) INTO @keep_rows FROM ceiling_docs;
connection default;
DELETE FROM ceiling_docs WHERE id BETWEEN 2 AND 1499 OR id BETWEEN 1501 AND 2500;
connection ceiling_keeper;
SELECT COUNT(*) INTO @old_population FROM ceiling_docs;
--let $assert_text=The keeper still sees all old rows after deletion
let $assert_cond= [SELECT @old_population] = 3000;
--source include/assert.inc
connection default;
SET vector_search_probes=1,vector_search_max_expansion_postings=0;
SET @center=TO_VECTOR('[1500,0,0]');
SELECT COUNT(*),COALESCE(SUM(id=1500),0) INTO @cluster_count,@middle_count FROM
 (SELECT id FROM ceiling_docs FORCE INDEX(vi)
  ORDER BY VECTOR_DISTANCE(v,@center,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
--let $assert_text=The sparse middle list contains only its one visible row
let $assert_cond=
  [SELECT @cluster_count] = 1 AND
  [SELECT @middle_count] = 1;
--source include/assert.inc

CREATE USER ceiling_reader;
GRANT SELECT ON test.ceiling_docs TO ceiling_reader;
connect (ceiling_reader,localhost,ceiling_reader,,test);
SET sql_mode='';
--disable_warnings
SET vector_search_probes=999,vector_search_max_neighbors=999,
    vector_search_max_expansion_postings=999;
--enable_warnings
--let $assert_text=An ordinary session can set controls but cannot exceed startup ceilings
let $assert_cond=
  [SELECT @@vector_search_probes] = 1 AND
  [SELECT @@vector_search_max_neighbors] = 10 AND
  [SELECT @@vector_search_max_expansion_postings] = 2;
--source include/assert.inc
--error ER_SPECIFIC_ACCESS_DENIED_ERROR
SET GLOBAL vector_search_max_neighbors=10;
--error ER_UNKNOWN_SYSTEM_VARIABLE
SET SESSION maximum_vector_search_max_neighbors=10;
SET vector_search_probes=0,vector_search_max_expansion_postings=0;
SET @q=TO_VECTOR('[0,0,0]'),@far=TO_VECTOR('[3000,0,0]');
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM ceiling_docs FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY;
--let $assert_text=Ceiling test uses ANN
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
SELECT COUNT(*) INTO @n FROM
 (SELECT id FROM ceiling_docs FORCE INDEX(vi)
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
--let $assert_text=Zero probes resolves the backend default and then clamps it to one list
let $assert_cond= [SELECT @n] = 1;
--source include/assert.inc
SET vector_search_max_neighbors=DEFAULT;
SELECT COUNT(*) INTO @n FROM
 (SELECT id FROM ceiling_docs FORCE INDEX(vi)
  ORDER BY VECTOR_DISTANCE(v,@far,EUCLIDEAN) FETCH APPROXIMATE FIRST 1000000 ROWS ONLY) hits;
--let $assert_text=DEFAULT cannot bypass the effective candidate ceiling
let $assert_cond= [SELECT @n] = 10;
--source include/assert.inc
--disable_warnings
SELECT /*+ SET_VAR(vector_search_max_neighbors=999) */ COUNT(*) INTO @n FROM
 (SELECT id FROM ceiling_docs FORCE INDEX(vi)
  ORDER BY VECTOR_DISTANCE(v,@far,EUCLIDEAN) FETCH APPROXIMATE FIRST 1000000 ROWS ONLY) hits;
--enable_warnings
--let $assert_text=A hint cannot bypass the candidate ceiling
let $assert_cond= [SELECT @n] = 10;
--source include/assert.inc
--disable_warnings
SELECT /*+ SET_VAR(vector_search_max_expansion_postings=999) */ COUNT(*) INTO @n FROM
 (SELECT id FROM ceiling_docs FORCE INDEX(vi) WHERE id>2500
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
--enable_warnings
if (`SELECT @n<>0 OR @@vector_search_max_expansion_postings<>0`)
{
  --enable_result_log
  EXPLAIN FORMAT=TREE SELECT COUNT(*) FROM
   (SELECT id FROM ceiling_docs FORCE INDEX(vi) WHERE id>2500
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --disable_result_log
  if ($_ann_ceilings_result_log)
  {
    --enable_result_log
  }
}
--let $assert_text=Hint expansion is clamped and invisible postings consume its allowance
let $assert_cond=
  [SELECT @n] = 0 AND
  [SELECT @@vector_search_max_expansion_postings] = 0;
--source include/assert.inc
disconnect ceiling_reader;
connection ceiling_keeper;
ROLLBACK;
disconnect ceiling_keeper;
connection default;
DROP USER ceiling_reader;
DROP TABLE ceiling_docs;
SET cte_max_recursion_depth=DEFAULT;
--let $_ann_ceilings_result_log=
--echo # $capacity_backend administrator ceilings passed
