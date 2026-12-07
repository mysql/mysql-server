# The capacity policy is exercised through IVF_AUX_TABLE.
# The test's .combinations selects the optimizer, including new connections.
SET cte_max_recursion_depth=2100;
SET vector_search_probes=1,
    vector_search_max_neighbors=500;
SET @q=TO_VECTOR('[0,0,0]');
CREATE TABLE capacity_docs(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO capacity_docs WITH RECURSIVE seq(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM seq WHERE i<2048)
 SELECT i,TO_VECTOR(CONCAT('[',i,',0,0]')) FROM seq;
CREATE VECTOR INDEX vi ON capacity_docs(v)
  USING IVF_AUX_TABLE(distance=EUCLIDEAN,lists=1,encoding=sq8);
CREATE TABLE capacity_flags(id INT PRIMARY KEY,enabled INT NOT NULL);
INSERT INTO capacity_flags SELECT id,MOD(id,2) FROM capacity_docs;

--echo # A one-element heap caps LIMIT 10 at one result
SET vector_search_max_neighbors=1,vector_search_max_expansion_postings=0;
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM capacity_docs FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL AS uses_ann;
SELECT COUNT(*) AS returned_rows FROM
 (SELECT id FROM capacity_docs FORCE INDEX(vi)
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
SET vector_search_max_neighbors=500;

--echo # A 500-element heap caps LIMIT 1000, including prepared statements
PREPARE capacity_stmt FROM
 'SELECT COUNT(*) AS prepared_rows FROM
  (SELECT id FROM capacity_docs FORCE INDEX(vi)
   ORDER BY VECTOR_DISTANCE(v,TO_VECTOR("[0,0,0]"),EUCLIDEAN) FETCH APPROXIMATE FIRST ? ROWS ONLY) hits';
SET @k=1000;
--let $modes=2
while ($modes)
{
  --let $expansion= $modes
  --dec $expansion
  --echo # Expansion budget: $expansion; the single list cannot expand
  eval SET vector_search_max_expansion_postings=$expansion;
  EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM capacity_docs FORCE INDEX(vi)
   ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 1000 ROWS ONLY;
  SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL AS uses_ann;
  SELECT COUNT(*) AS returned_rows,COUNT(DISTINCT id) AS unique_rows FROM
   (SELECT id FROM capacity_docs FORCE INDEX(vi)
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 1000 ROWS ONLY) hits;
  EXECUTE capacity_stmt USING @k;
  --echo # A simplified-away predicate must obey the same cap
  SELECT COUNT(*) AS returned_rows FROM
   (SELECT id FROM capacity_docs FORCE INDEX(vi) WHERE 1=1
    ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 1000 ROWS ONLY) hits;
  --dec $modes
}
DEALLOCATE PREPARE capacity_stmt;

--echo # A post-filter can collect ten survivors within the candidate cap
SET vector_search_max_expansion_postings=1;
SELECT COUNT(*) AS returned_rows FROM
 (SELECT id FROM capacity_docs FORCE INDEX(vi) WHERE MOD(id,2)=0
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
--echo # Join filtering retains ANN and a nested-loop candidate stream
EXPLAIN FORMAT=JSON INTO @plan
 SELECT d.id FROM capacity_docs d FORCE INDEX(vi)
 STRAIGHT_JOIN capacity_flags f ON f.id=d.id WHERE MOD(f.enabled,2)=1
 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL AS uses_ann,
 JSON_SEARCH(@plan,'one','nested_loop') IS NOT NULL AS uses_nested_loop;
SELECT COUNT(*) AS returned_rows FROM
 (SELECT d.id FROM capacity_docs d FORCE INDEX(vi)
  STRAIGHT_JOIN capacity_flags f ON f.id=d.id WHERE MOD(f.enabled,2)=1
  ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;

DROP TABLE capacity_flags,capacity_docs;
SET vector_search_probes=DEFAULT,
    vector_search_max_neighbors=DEFAULT,
    vector_search_max_expansion_postings=DEFAULT,cte_max_recursion_depth=DEFAULT;
--echo # $capacity_backend candidate capacity and filtering passed
