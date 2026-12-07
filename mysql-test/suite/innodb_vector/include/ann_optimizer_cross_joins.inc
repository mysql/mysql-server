# Shared by both vector backends and both optimizer combinations. These are
# ordinary JOIN queries: do not add STRAIGHT_JOIN/NO_BNL to make ANN eligible.
# The planner must find an executable ANN alternative itself.
SET @saved_explain_version=@@explain_json_format_version;
SET explain_json_format_version=2;
SET vector_search_parallel=OFF,vector_search_probes=10,
    vector_search_max_expansion_postings=1000000,vector_search_max_neighbors=1000;
SET @q=STRING_TO_VECTOR('[0,1,2]');
CREATE TABLE ann_docs(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO ann_docs WITH RECURSIVE n(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<1000)
 SELECT i,STRING_TO_VECTOR(CONCAT('[',i,',',i+1,',',i+2,']')) FROM n;
eval CREATE VECTOR INDEX vi ON ann_docs(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=10);
CREATE TABLE ann_peer(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO ann_peer SELECT * FROM ann_docs;
CREATE TABLE ann_fanout(n INT PRIMARY KEY);
INSERT INTO ann_fanout VALUES(0),(1);

--let $shape=0
--let $remaining=7
while ($remaining)
{
  if ($shape==0)
  {
    --let $query=SELECT d.id,f.n FROM ann_docs d FORCE INDEX(vi),ann_fanout f WHERE d.id BETWEEN 20 AND 200 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY
  }
  if ($shape==1)
  {
    --let $query=SELECT d.id,f.n FROM ann_docs d FORCE INDEX(vi),ann_fanout f WHERE f.n>=0 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY
  }
  if ($shape==2)
  {
    --let $query=SELECT d.id,p.id AS peer_id FROM ann_docs d FORCE INDEX(vi) JOIN ann_peer p ON p.id=d.id WHERE d.id BETWEEN 20 AND 200 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY
  }
  if ($shape==3)
  {
    --let $query=SELECT d.id,p.id AS peer_id FROM ann_docs d FORCE INDEX(vi) JOIN ann_peer p ON p.id=d.id WHERE p.id BETWEEN 20 AND 200 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY
  }
  if ($shape==4)
  {
    --let $query=SELECT d.id,p.id AS peer_id FROM ann_docs d FORCE INDEX(vi) JOIN ann_peer p ON p.id=d.id AND d.id BETWEEN 20 AND 200 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY
  }
  if ($shape==5)
  {
    --let $query=SELECT d.id,p.id AS peer_id FROM ann_docs d FORCE INDEX(vi) JOIN ann_peer p ON p.id=d.id AND p.id BETWEEN 20 AND 200 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY
  }
  if ($shape==6)
  {
    # The indexed table is written second and the final sort needs both rows.
    --let $query=SELECT d.id,p.id AS peer_id FROM ann_peer p JOIN ann_docs d FORCE INDEX(vi) ON p.id=d.id AND p.id BETWEEN 20 AND 200 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN),VECTOR_DISTANCE(p.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY
  }
  eval EXPLAIN FORMAT=JSON INTO @plan $query;
  --let $assert_text=Original join shape must use a streaming ANN plan
  --let $vector_assert_value= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL AND JSON_SEARCH(@plan,'one','nested_loop') IS NOT NULL`
  --let $assert_cond= $vector_assert_value = 1
  --source include/assert.inc
  SET @before=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
  eval SELECT COUNT(*),COUNT(DISTINCT id) INTO @rows,@keys FROM ($query) hits;
  --let $assert_text=The joined ANN query fills LIMIT and preserves legitimate fanout
  let $assert_cond=
    [SELECT @rows] = 10 AND
    [SELECT @keys] = IF($shape<2,5,10);
  --source include/assert.inc
  --let $assert_text=The joined query actually executed IVF_AUX_TABLE
  SET @after=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
  --let $assert_cond= [SELECT @after] > [SELECT @before]
  --source include/assert.inc
  --inc $shape
  --dec $remaining
}

# LIMIT applies to joined SQL rows; ending halfway through a fanout is valid.
SELECT COUNT(*),COUNT(DISTINCT id) INTO @rows,@keys FROM
 (SELECT d.id,f.n FROM ann_docs d FORCE INDEX(vi) JOIN ann_fanout f ON TRUE
  ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 9 ROWS ONLY) hits;
--let $assert_text=LIMIT may stop after the first of two joined matches
let $assert_cond=
  [SELECT @rows] = 9 AND
  [SELECT @keys] = 5;
--source include/assert.inc
DELETE FROM ann_fanout;
SELECT COUNT(*) INTO @rows FROM
 (SELECT d.id FROM ann_docs d FORCE INDEX(vi) JOIN ann_fanout f ON TRUE
  ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
--let $assert_text=An empty inner relation produces no output
let $assert_cond= [SELECT @rows] = 0;
--source include/assert.inc
DROP TABLE ann_fanout,ann_peer,ann_docs;
SET vector_search_parallel=DEFAULT,vector_search_probes=DEFAULT,
    vector_search_max_expansion_postings=DEFAULT,vector_search_max_neighbors=DEFAULT;
SET explain_json_format_version=@saved_explain_version;
--echo # ANN cross joins, unconstrained inner joins, two-table sort and fanout verified
