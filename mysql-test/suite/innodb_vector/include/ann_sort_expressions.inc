# Suite combinations exercise both optimizers with IVF_AUX_TABLE.
# These tests separate sort placement from expression evaluation. Ordinary
# fields (including joined fields) and cheap deterministic expressions should
# not need an extra evaluation stage. Stored programs and nondeterministic
# expressions must preserve the value used for sorting through SQL output.
# A streaming temporary row is sufficient: no disk materialization is required.
SET explain_json_format_version=2;
SET vector_search_parallel=OFF,vector_search_probes=1,
    vector_search_max_neighbors=1000,vector_search_max_expansion_postings=0;
SET @q=TO_VECTOR('[0,0,0]');
CREATE TABLE ase_docs(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO ase_docs WITH RECURSIVE seq(n) AS
 (SELECT 1 UNION ALL SELECT n+1 FROM seq WHERE n<1000)
 SELECT n,TO_VECTOR(CONCAT('[',IF(n<=3,1,n),',0,0]')) FROM seq;
eval CREATE VECTOR INDEX vi ON ase_docs(v)
 USING $ann_algorithm(distance=EUCLIDEAN,lists=1,encoding=SQ8);
CREATE TABLE ase_tags(id INT PRIMARY KEY,doc_id INT NOT NULL,
                      label VARCHAR(20) NOT NULL,KEY(doc_id));
INSERT INTO ase_tags VALUES
 (1,1,'z'),(2,1,'a'),(3,2,'y'),(4,2,'b'),(5,3,'x'),(6,3,'c');

delimiter |;
CREATE FUNCTION ase_negative(i INT) RETURNS INT DETERMINISTIC NO SQL
RETURN -i|
CREATE FUNCTION ase_sequence(i INT) RETURNS INT NOT DETERMINISTIC NO SQL
BEGIN
  SET @ase_calls=COALESCE(@ase_calls,0)+1;
  RETURN -@ase_calls;
END|
delimiter ;|

--echo # Distance alone: no extra expression-preservation stage
--let $sort_direct=1
--let $sort_ann=1
--let $sort_query= SELECT VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d FROM ase_docs FORCE INDEX(vi) ORDER BY d FETCH APPROXIMATE FIRST 3 rows
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
eval $sort_query;

--echo # Base-table field tiebreaker, also projected through an alias
--let $sort_ann=1
--let $sort_query= SELECT VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d,id AS s FROM ase_docs FORCE INDEX(vi) ORDER BY d,s DESC FETCH APPROXIMATE FIRST 3 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
eval $sort_query;

--echo # Cheap deterministic function is not a stored program or nondeterministic
--let $sort_ann=1
--let $sort_query= SELECT VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d,ABS(id-4) AS s FROM ase_docs FORCE INDEX(vi) WHERE id<=3 ORDER BY d,s FETCH APPROXIMATE FIRST 3 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
eval $sort_query;

# Include all six joined survivors, so arbitrary ANN tie order cannot change
# their membership. Their final order and payload must come from the inner row,
# not whichever inner row happens to remain in a table buffer after the join.
--echo # Joined field and fanout: direct sort preserves every inner row
--let $sort_ann=1
--let $sort_query= SELECT VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) AS distance,t.id,t.label FROM ase_docs d FORCE INDEX(vi) STRAIGHT_JOIN ase_tags t ON t.doc_id=d.id WHERE d.id<=3 ORDER BY distance,t.label FETCH APPROXIMATE FIRST 6 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
eval $sort_query;

--echo # Cheap expression involving both tables also permits direct sorting
--let $sort_ann=1
--let $sort_query= SELECT VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) AS distance,d.id+t.id AS s,t.label FROM ase_docs d FORCE INDEX(vi) STRAIGHT_JOIN ase_tags t ON t.doc_id=d.id WHERE d.id<=3 ORDER BY distance,s,t.label FETCH APPROXIMATE FIRST 6 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
eval $sort_query;

--echo # Stored program: preserve its value even when declared deterministic
--let $sort_direct=0
--let $sort_ann=1
--let $sort_query= SELECT VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d,ase_negative(id) AS s FROM ase_docs FORCE INDEX(vi) WHERE id<=3 ORDER BY d,s FETCH APPROXIMATE FIRST 3 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
eval $sort_query;

# Ordinary-access controls establish the desired semantics independently of
# ANN. Omitting id from output avoids coupling the expected result to tied ANN
# proposal order: all distances are equal and s itself determines final order.
--echo # Ordinary scan preserves a nondeterministic stored-function value
--let $sort_ann=0
--let $sort_query= SELECT VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d,ase_sequence(id) AS s FROM ase_docs IGNORE INDEX(vi) WHERE id<=3 ORDER BY d,s FETCH APPROXIMATE FIRST 3 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
SET @ase_calls=0;
eval $sort_query;
SELECT @ase_calls AS calls;

--echo # Seeded RAND is nondeterministic without being a stored program
# The seed makes the expected output repeatable. ROUND stabilizes printed
# precision; ORDER BY references that same expression, exposing reevaluation.
--let $sort_ann=0
--let $sort_query= SELECT VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d,ROUND(RAND(17),6) AS s FROM ase_docs IGNORE INDEX(vi) WHERE id<=3 ORDER BY d,s FETCH APPROXIMATE FIRST 3 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
eval $sort_query;
--let $sort_ann=1
--let $sort_query= SELECT VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d,ROUND(RAND(17),6) AS s FROM ase_docs FORCE INDEX(vi) WHERE id<=3 ORDER BY d,s FETCH APPROXIMATE FIRST 3 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
eval $sort_query;

--echo # ANN must display the same values it used as sort keys
--let $sort_ann=1
--let $sort_query= SELECT VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d,ase_sequence(id) AS s FROM ase_docs FORCE INDEX(vi) WHERE id<=3 ORDER BY d,s FETCH APPROXIMATE FIRST 3 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
SET @ase_calls=0;
eval $sort_query;
SELECT @ase_calls AS calls;

--echo # Joined nondeterministic tiebreaker is evaluated per surviving SQL row
--let $sort_ann=1
--let $sort_query= SELECT VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) AS distance,ase_sequence(t.id) AS s FROM ase_docs d FORCE INDEX(vi) STRAIGHT_JOIN ase_tags t ON t.doc_id=d.id WHERE d.id<=3 ORDER BY distance,s FETCH APPROXIMATE FIRST 6 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
SET @ase_calls=0;
eval $sort_query;
SELECT @ase_calls AS calls;

--echo # Prepared execution must preserve values afresh on each invocation
PREPARE ase_stmt FROM
 'SELECT VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d,ase_sequence(id) AS s
  FROM ase_docs FORCE INDEX(vi) WHERE id<=3 ORDER BY d,s FETCH APPROXIMATE FIRST 3 ROWS';
SET @ase_calls=0;
EXECUTE ase_stmt;
SELECT @ase_calls AS calls;
SET @ase_calls=0;
EXECUTE ase_stmt;
SELECT @ase_calls AS calls;
DEALLOCATE PREPARE ase_stmt;

--echo # Preservation must evaluate only K survivors, not the whole candidate pool
--let $sort_ann=1
--let $sort_query= SELECT VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d,ase_sequence(id) AS s FROM ase_docs FORCE INDEX(vi) WHERE id<=20 ORDER BY d,s FETCH APPROXIMATE FIRST 3 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
SET @ase_calls=0;
eval $sort_query;
SELECT @ase_calls AS calls;

--echo # Joined fanout is limited before preserving expression values
--let $sort_query= SELECT VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) AS distance,ase_sequence(t.id) AS s FROM ase_docs d FORCE INDEX(vi) STRAIGHT_JOIN ase_tags t ON t.doc_id=d.id WHERE d.id<=3 ORDER BY distance,s FETCH APPROXIMATE FIRST 3 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
SET @ase_calls=0;
eval $sort_query;
SELECT @ase_calls AS calls;

# The traditional executor must also preserve expressions when filesort needs
# row IDs, requiring a materialized temporary table rather than a stream.
--let $ase_force_rowids= `SELECT VERSION() LIKE '%debug%' AND @@optimizer_switch LIKE '%hypergraph_optimizer=off%'`
--disable_query_log
if ($ase_force_rowids)
{
  SET @ase_saved_debug=@@session.debug;
  SET SESSION debug='+d,filesort_force_sort_row_ids';
}
--enable_query_log
--echo # Preserved joined values also survive row-ID filesort
--let $sort_ann=1
--let $sort_query= SELECT VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) AS distance,ase_sequence(t.id) AS s FROM ase_docs d FORCE INDEX(vi) STRAIGHT_JOIN ase_tags t ON t.doc_id=d.id WHERE d.id<=3 ORDER BY distance,s FETCH APPROXIMATE FIRST 3 ROWS
--source suite/innodb_vector/include/ann_sort_expression_plan.inc
if ($ase_force_rowids)
{
  --let $ase_has_materialize= `SELECT JSON_SEARCH(@sort_plan,'one','materialize') IS NOT NULL`
  if (!$ase_has_materialize)
  {
    --die Row-ID filesort must materialize the preserved ANN expressions
  }
}
SET @ase_calls=0;
eval $sort_query;
SELECT @ase_calls AS calls;
--disable_query_log
if ($ase_force_rowids)
{
  SET SESSION debug=@ase_saved_debug;
  SET @ase_saved_debug=NULL;
}
--enable_query_log

DROP FUNCTION ase_sequence;
DROP FUNCTION ase_negative;
DROP TABLE ase_tags,ase_docs;
SET explain_json_format_version=DEFAULT;
SET vector_search_parallel=DEFAULT,vector_search_probes=DEFAULT,
    vector_search_max_neighbors=DEFAULT,vector_search_max_expansion_postings=DEFAULT;
