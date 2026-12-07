# Run with $ann_algorithm set to IVF_AUX_TABLE. Assertions inspect the plan
# and the joined result. The TAB case also checks its execution counter.
# This fixture deliberately tests hypergraph join-order enumeration and
# ANN-driving outer joins. The paired ann_optimizer_joins fixture covers
# the inner lookup joins supported by both planners.
--source include/have_hypergraph.inc
SET @q=STRING_TO_VECTOR('[0,1,2]');
# Keep replacement candidates for joined predicates under the common request
# policy. Iterative OFF intentionally retains only K without own row changes.
SET SESSION vector_search_probes=10,vector_search_max_expansion_postings=1000000,
    vector_search_max_neighbors=128;
CREATE TABLE ann_docs(id INT PRIMARY KEY, v VECTOR(3) NOT NULL);
INSERT INTO ann_docs WITH RECURSIVE n(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<1000)
 SELECT i,STRING_TO_VECTOR(CONCAT('[',i,',',i+1,',',i+2,']')) FROM n;
eval CREATE VECTOR INDEX vi ON ann_docs(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=10);
CREATE TABLE ann_flags(id INT PRIMARY KEY, enabled INT NOT NULL);
INSERT INTO ann_flags SELECT id,1 FROM ann_docs;

# Eligibility is independent of hints; cost comparison may still select exact
# search for this small three-dimensional dataset. Check the proposals rather
# than requiring ANN to win every cost comparison.
SET optimizer_trace='enabled=on';
EXPLAIN FORMAT=JSON INTO @plan
 SELECT d.id FROM ann_docs d JOIN ann_flags f ON f.id=d.id
 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
SELECT TRACE INTO @join_trace FROM information_schema.optimizer_trace;
SET optimizer_trace='enabled=off';
--let $assert_text=Unhinted joined query considers an ANN access path
--let $assert_cond= `SELECT LOCATE('INDEX_DISTANCE_SCAN',@join_trace)>0`
--source include/assert.inc

# Reject the first ten candidates in the joined table, not in the vector table.
# This makes a misplaced LIMIT below the join observably underfill the result.
SELECT GROUP_CONCAT(id) INTO @first_ten FROM
 (SELECT id FROM ann_docs FORCE INDEX(vi)
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
UPDATE ann_flags SET enabled=0 WHERE FIND_IN_SET(id,@first_ten);
EXPLAIN FORMAT=JSON INTO @plan
 SELECT d.id FROM ann_docs d FORCE INDEX(vi) JOIN ann_flags f ON f.id=d.id
 WHERE f.enabled%2=1 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
--let $assert_text=Joined filtered search considers ANN and preserves its stream through nested loops
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL AND JSON_SEARCH(@plan,'one','nested_loop') IS NOT NULL AND JSON_SEARCH(@plan,'one','hash') IS NULL`
--source include/assert.inc
SET @join_queries_before=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
--let $assert_text=Join filtering requests further candidates until ten joined rows survive
--let $assert_cond= `SELECT COUNT(*)=10 AND COUNT(DISTINCT id)=10 AND SUM(FIND_IN_SET(id,@first_ten)>0)=0 FROM (SELECT d.id FROM ann_docs d FORCE INDEX(vi) JOIN ann_flags f ON f.id=d.id WHERE f.enabled%2=1 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits`
--source include/assert.inc
--let $assert_text=The joined statement actually executed the auxiliary-table ANN backend
--let $assert_cond= `SELECT queries>@join_queries_before FROM information_schema.innodb_vector_indexes WHERE index_name='vi'`
--source include/assert.inc

# Fanout counts joined rows, not distinct ANN primary keys. A second join also
# checks that the pending survivor limit propagates through multiple joins.
CREATE TABLE ann_tags(id INT PRIMARY KEY, doc_id INT, KEY(doc_id));
INSERT INTO ann_tags SELECT id*3,id FROM ann_docs;
INSERT INTO ann_tags SELECT id*3+1,id FROM ann_docs;
INSERT INTO ann_tags SELECT id*3+2,id FROM ann_docs;
--let $assert_text=Fanout and multiple joins count ten output rows rather than ten vector keys
--let $assert_cond= `SELECT COUNT(*)=10 AND COUNT(DISTINCT id)=4 FROM (SELECT d.id FROM ann_docs d FORCE INDEX(vi) JOIN ann_flags f ON f.id=d.id JOIN ann_tags t ON t.doc_id=d.id WHERE f.enabled%2=1 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits`
--source include/assert.inc

# A completed ANN fragment keeps its own LIMIT, even when an outer join/filter
# discards all ten rows. Do not reinterpret that as a request to refill it.
EXPLAIN FORMAT=JSON INTO @plan
 SELECT hits.id FROM
 (SELECT id FROM ann_docs FORCE INDEX(vi)
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits
 JOIN ann_flags f ON f.id=hits.id WHERE f.enabled%2=1;
--let $assert_text=An ANN subquery remains ANN in a larger joined query
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
--let $assert_text=Outer filtering does not move an explicit subquery LIMIT above its join
--let $assert_cond= `SELECT COUNT(*)=0 FROM (SELECT id FROM ann_docs FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits JOIN ann_flags f ON f.id=hits.id WHERE f.enabled%2=1`
--source include/assert.inc

# The preserved side of an outer join can drive ANN, with null extension still
# handled by the ordinary join iterator.
DELETE FROM ann_flags WHERE FIND_IN_SET(id,@first_ten);
EXPLAIN FORMAT=JSON INTO @plan
 SELECT d.id,f.id AS matched FROM ann_docs d FORCE INDEX(vi)
 LEFT JOIN ann_flags f ON f.id=d.id
 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
--let $assert_text=ANN may drive the preserved side of a LEFT JOIN
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
--let $assert_text=Outer join preserves unmatched nearest candidates
--let $assert_cond= `SELECT COUNT(*)=10 AND COUNT(matched)=0 FROM (SELECT d.id,f.id AS matched FROM ann_docs d FORCE INDEX(vi) LEFT JOIN ann_flags f ON f.id=d.id ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits`
--source include/assert.inc

# Mandatory join order can prevent the vector table from driving the stream.
# FORCE INDEX must then retain ordinary access, including NULL-complemented
# rows on the weak side of an outer join. Exercise IVF_AUX_TABLE through this
# shared fixture, as well as explicit and hinted inner-join ordering.
INSERT INTO ann_flags VALUES(2001,1);
--let $fallback_case=1
while ($fallback_case <= 3)
{
  --let $fallback_join=LEFT JOIN
  --let $fallback_hint=
  if ($fallback_case == 2)
  {
    --let $fallback_join=STRAIGHT_JOIN
  }
  if ($fallback_case == 3)
  {
    --let $fallback_join=JOIN
    --let $fallback_hint=/*+ JOIN_ORDER(f,d) */
  }
  --let $fallback_query=SELECT $fallback_hint f.id AS fid,d.id AS did FROM ann_flags f $fallback_join ann_docs d FORCE INDEX(vi) ON d.id=f.id ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN),f.id FETCH APPROXIMATE FIRST 10 ROWS ONLY
  eval EXPLAIN FORMAT=JSON INTO @plan $fallback_query;
  --let $assert_text=An inner-side vector table keeps ordinary access despite FORCE INDEX
  --let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NULL`
  --source include/assert.inc
  eval SELECT GROUP_CONCAT(CONCAT(fid,':',IFNULL(did,'NULL')) ORDER BY fid,did)
    INTO @fallback_ids FROM ($fallback_query) hits;
  eval SELECT GROUP_CONCAT(CONCAT(fid,':',IFNULL(did,'NULL')) ORDER BY fid,did)
    INTO @oracle_ids FROM
    (SELECT $fallback_hint f.id AS fid,d.id AS did
     FROM ann_flags f $fallback_join ann_docs d IGNORE INDEX(vi) ON d.id=f.id
     ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN),f.id FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
  --let $assert_text=The fallback returns the same ten joined rows as ordinary access
  --let $assert_cond= `SELECT @fallback_ids=@oracle_ids AND LENGTH(@fallback_ids)-LENGTH(REPLACE(@fallback_ids,',',''))=9`
  --source include/assert.inc
  --inc $fallback_case
}
DELETE FROM ann_flags WHERE id=2001;

# Pagination and mismatched metrics retain exact fallback.
EXPLAIN FORMAT=JSON INTO @plan
 SELECT d.id FROM ann_docs d FORCE INDEX(vi) JOIN ann_tags t ON t.doc_id=d.id
 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) OFFSET 3 ROWS FETCH APPROXIMATE FIRST 10 ROWS ONLY;
--let $assert_text=OFFSET keeps exact semantics in joined queries
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NULL`
--source include/assert.inc
EXPLAIN FORMAT=JSON INTO @plan
 SELECT d.id FROM ann_docs d FORCE INDEX(vi) JOIN ann_tags t ON t.doc_id=d.id
 ORDER BY VECTOR_DISTANCE(d.v,@q,COSINE) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
--let $assert_text=A different distance metric cannot select this ANN index
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NULL`
--source include/assert.inc

DROP TABLE ann_tags,ann_flags,ann_docs;
SET SESSION vector_search_probes=DEFAULT,
    vector_search_max_expansion_postings=DEFAULT,vector_search_max_neighbors=DEFAULT;
--echo # ANN joins: filtering, fanout, subquery LIMIT, outer join and exact fallback verified
--source include/disable_hypergraph.inc
