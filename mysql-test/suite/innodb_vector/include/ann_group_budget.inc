# Two separated lists: eight near rows fail the predicate; every far row passes.
# A completed group can expand only if it discarded no eligible posting.
SET cte_max_recursion_depth=2100;
SET vector_search_probes=1,vector_search_max_neighbors=10,
    vector_search_max_expansion_postings=1000000,vector_search_parallel=OFF;
SET @q=TO_VECTOR('[0,0,0]');
CREATE TABLE group_docs(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO group_docs VALUES(1,TO_VECTOR('[0,0,0]')),
                            (9,TO_VECTOR('[100,0,0]'));
INSERT INTO group_docs WITH RECURSIVE seq(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM seq WHERE i<2048)
 SELECT i,IF(i<=8,TO_VECTOR('[0,0,0]'),TO_VECTOR('[100,0,0]'))
 FROM seq WHERE i NOT IN (1,9);
# Train on balanced clusters first. With only eight near training rows,
# ScaNN can collapse this fixture to one populated partition. The test needs
# two lists, not a particular outcome of imbalanced centroid training.
UPDATE group_docs SET v=TO_VECTOR('[0,0,0]') WHERE id BETWEEN 9 AND 1024;
CREATE VECTOR INDEX vi ON group_docs(v)
  USING IVF_AUX_TABLE(distance=EUCLIDEAN,lists=2,encoding=sq8);
UPDATE group_docs SET v=TO_VECTOR('[100,0,0]') WHERE id BETWEEN 9 AND 1024;
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM group_docs FORCE INDEX(vi)
 WHERE id>8 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY;
--let $assert_text=Group budget regression must use ANN
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc

--let $parallel_modes=2
while ($parallel_modes)
{
  eval SET vector_search_parallel=($parallel_modes=1);
  SET vector_search_probes=1,vector_search_max_neighbors=10;
  SELECT COUNT(*),COUNT(DISTINCT id) INTO @n,@distinct_n FROM
   (SELECT id FROM group_docs FORCE INDEX(vi) WHERE id>8
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --let $assert_text=Eight eligible proposals leave allowance to open the second group
  let $assert_cond=
    [SELECT @n] = 4 AND
    [SELECT @distinct_n] = 4;
  --source include/assert.inc

  SET vector_search_probes=2;
  SELECT COUNT(*) INTO @n FROM
   (SELECT id FROM group_docs FORCE INDEX(vi) WHERE id>8
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --let $assert_text=One group retains eight near failures and only two far survivors
  let $assert_cond= [SELECT @n] = 2;
  --source include/assert.inc

  SET vector_search_max_neighbors=12;
  SELECT COUNT(*) INTO @n FROM
   (SELECT id FROM group_docs FORCE INDEX(vi) WHERE id>8
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --let $assert_text=A larger selectivity allowance retains four far survivors
  let $assert_cond= [SELECT @n] = 4;
  --source include/assert.inc

  SET vector_search_probes=1,vector_search_max_expansion_postings=0;
  SELECT COUNT(*) INTO @n FROM
   (SELECT id FROM group_docs FORCE INDEX(vi) WHERE id>8
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  --let $assert_text=Zero expansion allowance stops after the first group
  let $assert_cond= [SELECT @n] = 0;
  --source include/assert.inc

  SET vector_search_max_expansion_postings=1,vector_search_max_neighbors=3000;
  SELECT COUNT(*),COUNT(DISTINCT id) INTO @n,@distinct_n FROM
   (SELECT id FROM group_docs FORCE INDEX(vi)
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3000 ROWS ONLY) hits;
  --let $assert_text=Without filtering a sparse first group continues toward LIMIT
  let $assert_cond=
    [SELECT @n] = 2048 AND
    [SELECT @distinct_n] = 2048;
  --source include/assert.inc
  SET vector_search_max_expansion_postings=1000000;
  --dec $parallel_modes
}
DROP TABLE group_docs;
SET vector_search_probes=DEFAULT,vector_search_max_neighbors=DEFAULT,
    vector_search_max_expansion_postings=DEFAULT,vector_search_parallel=DEFAULT,
    cte_max_recursion_depth=DEFAULT;
--echo # $capacity_backend group expansion budget passed
