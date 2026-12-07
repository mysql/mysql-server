# Three separated lists, with old versions retained to test physical work.
--let $_ann_expansion_result_log= $ENABLE_RESULT_LOG
SET cte_max_recursion_depth=3100;
SET vector_search_probes=1,vector_search_max_neighbors=10,
    vector_search_max_expansion_postings=0,vector_search_parallel=OFF;
SET @q=TO_VECTOR('[0,0,0]');
CREATE TABLE expansion_docs(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO expansion_docs WITH RECURSIVE seq(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM seq WHERE i<3000)
 SELECT i,TO_VECTOR(CONCAT('[',i,',0,0]')) FROM seq;
eval CREATE VECTOR INDEX vi ON expansion_docs(v)
 USING $capacity_backend(distance=EUCLIDEAN,lists=3);

# Distinct, spread-out training values avoid empty partitions caused by
# choosing repeated identical starting centers. Check the resulting layout
# after sparsifying it; the regression needs three different groups.
# Keep deleted physical postings from being purged. Subsequent scans have a
# newer view: their middle list has one eligible record but many examined ones.
connect (expansion_keeper,localhost,root,,test);
SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ;
START TRANSACTION WITH CONSISTENT SNAPSHOT;
SELECT COUNT(*) INTO @kept_rows FROM expansion_docs;
connection default;
DELETE FROM expansion_docs WHERE id BETWEEN 11 AND 1499 OR id BETWEEN 1501 AND 2500;
connection expansion_keeper;
SELECT COUNT(*) INTO @old_population FROM expansion_docs;
--let $assert_text=The keeper still sees all old rows after deletion
let $assert_cond=
  [SELECT @old_population] = 3000;
--source include/assert.inc
connection default;
SET vector_search_probes=1,vector_search_max_expansion_postings=0;
SET @center=TO_VECTOR('[1500,0,0]');
SELECT COUNT(*),COALESCE(SUM(id=1500),0) INTO @cluster_count,@middle_count FROM
 (SELECT id FROM expansion_docs FORCE INDEX(vi)
  ORDER BY VECTOR_DISTANCE(v,@center,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
--let $assert_text=The sparse middle list contains only its one visible row
let $assert_cond=
  [SELECT @cluster_count] = 1 AND
  [SELECT @middle_count] = 1;
--source include/assert.inc


EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM expansion_docs FORCE INDEX(vi)
 WHERE id>2500 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY;
--let $assert_text=Expansion regression exercises ANN
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc

--let $parallel_modes=2
while ($parallel_modes)
{
  eval SET vector_search_parallel=($parallel_modes=1);
  SET vector_search_probes=1,vector_search_max_neighbors=10;
  SET vector_search_max_expansion_postings=0;
  SELECT COUNT(*) INTO @n FROM
   (SELECT id FROM expansion_docs FORCE INDEX(vi) WHERE id>2500
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --let $assert_text=Zero allowance forbids expansion even when a full heap has not discarded anything
  let $assert_cond= [SELECT @n] = 0;
  --source include/assert.inc

  # Unfiltered queries also need continuation when the initial list has
  # fewer than K visible rows. With H=K, the sparse list does not overflow.
  SELECT COUNT(*) INTO @n FROM
   (SELECT id FROM expansion_docs FORCE INDEX(vi)
    ORDER BY VECTOR_DISTANCE(v,@center,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --let $assert_text=Unfiltered zero-allowance scan stops at its sparse initial list
  let $assert_cond= [SELECT @n] = 1;
  --source include/assert.inc
  SET vector_search_max_expansion_postings=1;
  SELECT COUNT(*),COUNT(DISTINCT id) INTO @n,@unique_n FROM
   (SELECT id FROM expansion_docs FORCE INDEX(vi)
    ORDER BY VECTOR_DISTANCE(v,@center,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --let $assert_text=Unfiltered scan completes another group to fill LIMIT
  let $assert_cond=
    [SELECT @n] = 4 AND
    [SELECT @unique_n] = 4;
  --source include/assert.inc

  SET vector_search_max_expansion_postings=2;
  SELECT COUNT(*) INTO @n FROM
   (SELECT id FROM expansion_docs FORCE INDEX(vi) WHERE id>2500
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
if (`SELECT @n<>0`)
{
  --enable_result_log
  SELECT @n,@@vector_search_probes,@@vector_search_max_neighbors,@@vector_search_max_expansion_postings;
  EXPLAIN FORMAT=TREE SELECT COUNT(*) FROM
   (SELECT id FROM expansion_docs FORCE INDEX(vi) WHERE id>2500
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --disable_result_log
  if ($_ann_expansion_result_log)
  {
    --enable_result_log
  }
}
  --let $assert_text=Invisible middle-list postings consume expansion work before the third list
  let $assert_cond= [SELECT @n] = 0;
  --source include/assert.inc

  SET vector_search_max_expansion_postings=100000;
  SELECT COUNT(*),COUNT(DISTINCT id) INTO @n,@unique_n FROM
   (SELECT id FROM expansion_docs FORCE INDEX(vi) WHERE id>2500
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --let $assert_text=Exactly H eligible postings in the initial list permits expansion
  let $assert_cond=
    [SELECT @n] = 4 AND
    [SELECT @unique_n] = 4;
  --source include/assert.inc

  # The middle list is closest, followed by the far list. A one-posting
  # allowance must still complete the far list and deliver its candidates.
  SET @middle=TO_VECTOR('[1750,0,0]');
  SET vector_search_max_expansion_postings=1;
  SELECT COUNT(*) INTO @n FROM
   (SELECT id FROM expansion_docs FORCE INDEX(vi) WHERE id>2500
    ORDER BY VECTOR_DISTANCE(v,@middle,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --let $assert_text=An expansion group completes even after crossing its allowance
  let $assert_cond= [SELECT @n] = 4;
  --source include/assert.inc

  INSERT INTO expansion_docs VALUES(3001,TO_VECTOR('[0,0,0]'));
  SET vector_search_max_expansion_postings=100000;
  SELECT COUNT(*) INTO @n FROM
   (SELECT id FROM expansion_docs FORCE INDEX(vi) WHERE id BETWEEN 2501 AND 3000
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --let $assert_text=H plus one eligible postings forbids expansion
  let $assert_cond= [SELECT @n] = 0;
  --source include/assert.inc
  DELETE FROM expansion_docs WHERE id=3001;

  SET vector_search_probes=3,vector_search_max_expansion_postings=0;
  SELECT COUNT(*) INTO @n FROM
   (SELECT id FROM expansion_docs FORCE INDEX(vi)
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 1000000 ROWS ONLY) hits;
  --let $assert_text=Large LIMIT cannot exceed per-group candidate cap
  let $assert_cond= [SELECT @n] = 10;
  --source include/assert.inc
  --dec $parallel_modes
}

connection expansion_keeper;
ROLLBACK;
disconnect expansion_keeper;
connection default;
DROP TABLE expansion_docs;
SET cte_max_recursion_depth=DEFAULT,vector_search_probes=DEFAULT,
    vector_search_max_neighbors=DEFAULT,vector_search_max_expansion_postings=DEFAULT,
    vector_search_parallel=DEFAULT;
--let $_ann_expansion_result_log=
--echo # $capacity_backend expansion work and candidate limits passed
