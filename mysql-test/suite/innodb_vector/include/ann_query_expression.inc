# Inputs: $ann_algorithm. Compare the SQL meaning of query-vector expressions
# with ordinary access. This does not assume a particular evaluation count for
# execution constants: SQL permits their evaluation during optimization.
SET vector_search_probes=1,
 vector_search_parallel=OFF,vector_search_max_expansion_postings=0;
CREATE TABLE ann_expr(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
# Keep this an expression-semantics test, not a recall test. IVF_AUX_TABLE uses SQ8:
# a 1..1000 coordinate range can quantize adjacent rows to the same posting
# score and legitimately lose the exact nearest row with LIMIT 1. With maximum
# magnitude 127, its scalar multiplier is 1. The unique vectors 17 and 29 are
# represented exactly; all other rows are far away at 127. The assertions below
# can therefore keep checking the exact expected PK for both query expressions.
INSERT INTO ann_expr WITH RECURSIVE n(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<1000)
 SELECT i,TO_VECTOR(CONCAT('[',IF(i IN (17,29),i,127),',0,0]')) FROM n;
eval CREATE VECTOR INDEX vi ON ann_expr(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=1);

SET @x=17;
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM ann_expr FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR(CONCAT('[',@x,',0,0]')),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
--let $assert_text=A valid execution-constant expression is eligible for ANN
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
SELECT id INTO @ann FROM ann_expr FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR(CONCAT('[',@x,',0,0]')),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
SELECT id INTO @ordinary FROM ann_expr IGNORE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR(CONCAT('[',@x,',0,0]')),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
--let $assert_text=ANN and ordinary access use the same expression value
let $assert_cond=
  [SELECT @ann] = 17 AND
  [SELECT @ordinary] = [SELECT @ann];
--source include/assert.inc

# The expression's selected branch is valid; its other branch must not raise.
SELECT id INTO @ann FROM ann_expr FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,IF(@x=17,TO_VECTOR('[17,0,0]'),TO_VECTOR('invalid')),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
SELECT id INTO @ordinary FROM ann_expr IGNORE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,IF(@x=17,TO_VECTOR('[17,0,0]'),TO_VECTOR('invalid')),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
--let $assert_text=Conditional query-vector evaluation preserves its short circuit
let $assert_cond=
  [SELECT @ann] = 17 AND
  [SELECT @ordinary] = [SELECT @ann];
--source include/assert.inc

PREPARE ann_expr_ps FROM 'SELECT id INTO @ann FROM ann_expr FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,TO_VECTOR(CONCAT("[",@x,",0,0]")),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY';
SET @x='invalid';
--error ER_TO_VECTOR_CONVERSION
EXECUTE ann_expr_ps;
--error ER_TO_VECTOR_CONVERSION
SELECT id FROM ann_expr IGNORE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR(CONCAT('[',@x,',0,0]')),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
SET @x=29;
EXECUTE ann_expr_ps;
--let $assert_text=An expression error does not poison a subsequent prepared execution
let $assert_cond= [SELECT @ann] = 29;
--source include/assert.inc
DEALLOCATE PREPARE ann_expr_ps;

# Stored functions can have effects even if declared DETERMINISTIC. Such a
# declaration can make them execution-constant, but plain EXPLAIN must still
# not call them. Actual SELECTs must retain their result, effects and errors;
# this test deliberately does not prescribe their evaluation count.
delimiter |;
CREATE FUNCTION ann_expr_text() RETURNS VARCHAR(100) DETERMINISTIC NO SQL
BEGIN
 SET @ann_expr_calls=COALESCE(@ann_expr_calls,0)+1;
 IF @ann_expr_error THEN
  SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='query-vector expression error';
 END IF;
 RETURN '[29,0,0]';
END|
delimiter ;|
SET @ann_expr_calls=0,@ann_expr_error=0;
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM ann_expr FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR(ann_expr_text()),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
--let $assert_text=EXPLAIN does not call the function
let $assert_cond= [SELECT @ann_expr_calls] = 0;
--source include/assert.inc
--let $assert_text=A function with effects does not select an ANN path
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NULL`
--source include/assert.inc
SELECT id INTO @ann FROM ann_expr FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR(ann_expr_text()),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
--let $assert_text=SELECT evaluates the function and returns the correct row
let $assert_cond=
  [SELECT @ann] = 29 AND
  [SELECT @ann_expr_calls] > 0;
--source include/assert.inc
SET @ann_expr_calls=0;
SELECT id INTO @ordinary FROM ann_expr IGNORE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR(ann_expr_text()),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
--let $assert_text=Forced ordinary access has the same result and visible side effect
let $assert_cond=
  [SELECT @ordinary] = [SELECT @ann] AND
  [SELECT @ann_expr_calls] > 0;
--source include/assert.inc
SET @ann_expr_error=1;
SET @ann_expr_calls=0;
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM ann_expr FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR(ann_expr_text()),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
--let $assert_text=EXPLAIN does not execute a stored function that would raise an error
let $assert_cond= [SELECT @ann_expr_calls] = 0;
--source include/assert.inc
--let $assert_text=The failing function expression does not select an ANN path
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NULL`
--source include/assert.inc
--error ER_SIGNAL_EXCEPTION
SELECT id FROM ann_expr FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR(ann_expr_text()),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
--error ER_SIGNAL_EXCEPTION
SELECT id FROM ann_expr IGNORE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR(ann_expr_text()),EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
DROP FUNCTION ann_expr_text;
DROP TABLE ann_expr;
--echo # Query-vector expressions preserve values, errors, short circuits and function effects
