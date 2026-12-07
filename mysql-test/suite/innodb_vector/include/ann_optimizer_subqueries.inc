# Google approx_syntax_basic tests two independent ANN scalar subqueries in
# one SELECT. Checking only one subquery would miss cursor/admission state
# accidentally shared between query blocks. Exercise both optimizer choices.
SET @saved_explain=@@explain_json_format_version;
SET explain_json_format_version=2;
SET vector_search_probes=4,vector_search_parallel=OFF,
    vector_search_max_expansion_postings=1000000;
CREATE TABLE ann_sub_vectors(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO ann_sub_vectors VALUES
 (1,TO_VECTOR('[0,0,0]')),(2,TO_VECTOR('[10,0,0]')),
 (3,TO_VECTOR('[20,0,0]')),(4,TO_VECTOR('[30,0,0]'));
# IVF_AUX_TABLE needs 1000 training rows. Keep filler far from both query vectors.
INSERT INTO ann_sub_vectors WITH RECURSIVE seq(n) AS
 (SELECT 1001 UNION ALL SELECT n+1 FROM seq WHERE n<2000)
 SELECT n,TO_VECTOR('[0,100,0]') FROM seq;
eval CREATE VECTOR INDEX vi ON ann_sub_vectors(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=4,encoding=SQ8);
CREATE TABLE ann_sub_outer(n INT PRIMARY KEY);
INSERT INTO ann_sub_outer VALUES(1),(2),(3),(4),(5);

# First retain Google's literal-query-vector shape. Both scalar subqueries are
# cacheable: each must run once, while their results appear in all outer rows.
SET @before=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
SELECT COUNT(*),SUM(a=1 AND b=4) INTO @rows,@correct FROM
 (SELECT n,
  (SELECT id FROM ann_sub_vectors FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[0,0,0]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY) AS a,
  (SELECT id FROM ann_sub_vectors FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[30,0,0]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY) AS b
  FROM ann_sub_outer) results;
--let $assert_text=Literal scalar ANN subqueries retain five correct outer rows
let $assert_cond=
  [SELECT @rows] = 5 AND
  [SELECT @correct] = 5;
--source include/assert.inc
--let $assert_text=Each cacheable literal scalar subquery executes IVF_AUX_TABLE once
SET @after=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
--let $assert_cond= [SELECT @after] - [SELECT @before] = 2
--source include/assert.inc

PREPARE two_scans FROM
 'SELECT COUNT(*),SUM(a=@expected_a AND b=@expected_b) INTO @rows,@correct
  FROM (SELECT n,
   (SELECT id FROM ann_sub_vectors FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@qa,EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY) AS a,
   (SELECT id FROM ann_sub_vectors FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@qb,EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY) AS b
   FROM ann_sub_outer) results';
--let $round=0
while ($round<3)
{
  # A -> B -> A checks reuse as well as independence of the two query vectors.
  eval SET @expected_a=IF($round=1,4,1),@expected_b=IF($round=1,1,4);
  eval SET @qa=TO_VECTOR(IF($round=1,'[30,0,0]','[0,0,0]')),
           @qb=TO_VECTOR(IF($round=1,'[0,0,0]','[30,0,0]'));
  EXPLAIN FORMAT=JSON INTO @plan
   SELECT n,
    (SELECT id FROM ann_sub_vectors FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@qa,EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY) AS a,
    (SELECT id FROM ann_sub_vectors FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@qb,EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY) AS b
   FROM ann_sub_outer;
  --let $assert_text=Both independent scalar subqueries must have ANN access paths
  --let $vector_assert_value= `SELECT JSON_LENGTH(JSON_SEARCH(@plan,'all','index_distance_scan'))=2`
  --let $assert_cond= $vector_assert_value = 1
  --source include/assert.inc
  SET @before=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
  EXECUTE two_scans;
  --let $assert_text=Independent ANN query blocks retain all five outer rows and their own nearest key
  let $assert_cond=
    [SELECT @rows] = 5 AND
    [SELECT @correct] = 5;
  --source include/assert.inc
  # PTI_user_variable marks its query block UNCACHEABLE_RAND. Unlike the
  # literal control above, each subquery executes for each of five outer
  # rows. Check all ten real ANN executions, not an assumed cached result.
  --let $assert_text=Both user-variable scalar subqueries execute IVF_AUX_TABLE for each outer row
  SET @after=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
  --let $assert_cond= [SELECT @after] - [SELECT @before] = 10
  --source include/assert.inc
  --inc $round
}
DEALLOCATE PREPARE two_scans;
DROP TABLE ann_sub_outer,ann_sub_vectors;
SET explain_json_format_version=@saved_explain;
SET vector_search_probes=DEFAULT,vector_search_parallel=DEFAULT,
    vector_search_max_expansion_postings=DEFAULT;
--echo # Independent ANN scalar subqueries and prepared query vectors verified
