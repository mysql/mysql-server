# A vector index is not an equality index, even for a NULL key. Its postings
# omit NULL vectors, and its cursor accepts nearest-neighbor requests only.
# Ordinary NULL predicates must still find the NULL rows in the base table.
CREATE TABLE ann_null_rows(id INT PRIMARY KEY, v VECTOR(3));
INSERT INTO ann_null_rows VALUES
 (1,TO_VECTOR('[1,0,0]')),(2,TO_VECTOR('[0,1,0]')),
 (3,TO_VECTOR('[0,0,1]')),(4,TO_VECTOR('[1,1,1]')),(5,NULL),(6,NULL);
# IVF_AUX_TABLE requires at least 1000 non-NULL training rows. Keep the two NULL
# keys small and distinctive so all the assertions below remain easy to read.
INSERT INTO ann_null_rows WITH RECURSIVE n(i) AS
 (SELECT 7 UNION ALL SELECT i+1 FROM n WHERE i<1002)
 SELECT i,TO_VECTOR(CONCAT('[',i,',1,1]')) FROM n;
--eval CREATE VECTOR INDEX vi ON ann_null_rows(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=4)

EXPLAIN FORMAT=JSON INTO @null_plan
 SELECT COUNT(*),SUM(id) FROM ann_null_rows FORCE INDEX(vi) WHERE v IS NULL;
--let $assert_text=A NULL predicate must not use a vector index as an ordinary ref lookup
--let $assert_cond= `SELECT JSON_SEARCH(@null_plan,'one','vi') IS NULL`
--source include/assert.inc
--let $assert_text=An unhinted NULL aggregate returns its result row and both NULL base rows
SELECT COUNT(*),SUM(id) INTO @null_rows,@null_sum
FROM ann_null_rows WHERE v IS NULL;
let $assert_cond=
  [SELECT @null_rows] = 2 AND
  [SELECT @null_sum] = 11;
--source include/assert.inc
# VECTOR does not support scalar equality, including NULL-safe equality.
--error ER_WRONG_ARGUMENTS
SELECT COUNT(*) FROM ann_null_rows WHERE v <=> NULL;
--let $assert_text=A vector index hint cannot turn a NULL predicate into an unsupported equality scan
SELECT COUNT(*),SUM(id) INTO @null_rows,@null_sum
FROM ann_null_rows FORCE INDEX(vi) WHERE v IS NULL;
let $assert_cond=
  [SELECT @null_rows] = 2 AND
  [SELECT @null_sum] = 11;
--source include/assert.inc
--let $assert_text=The PRIMARY access control finds the same NULL base rows
SELECT COUNT(*),SUM(id) INTO @null_rows,@null_sum
FROM ann_null_rows FORCE INDEX(PRIMARY) WHERE v IS NULL;
let $assert_cond=
  [SELECT @null_rows] = 2 AND
  [SELECT @null_sum] = 11;
--source include/assert.inc
--let $assert_text=NULL filtering composes with a selective ordinary key predicate
SELECT COUNT(*),SUM(id) INTO @null_rows,@null_sum
FROM ann_null_rows WHERE v IS NULL AND id>5;
let $assert_cond=
  [SELECT @null_rows] = 1 AND
  [SELECT @null_sum] = 6;
--source include/assert.inc
CREATE TABLE ann_null_join(id INT PRIMARY KEY);
INSERT INTO ann_null_join VALUES(0),(5);
--let $assert_text=An inner lookup choice cannot use the vector index for NULL equality either
SELECT COUNT(*),SUM(t.id) INTO @null_rows,@null_sum
FROM ann_null_join j STRAIGHT_JOIN ann_null_rows t
  ON t.v IS NULL AND t.id>j.id;
let $assert_cond=
  [SELECT @null_rows] = 3 AND
  [SELECT @null_sum] = 17;
--source include/assert.inc
DROP TABLE ann_null_join,ann_null_rows;
--echo # Vector indexes are excluded from ordinary NULL equality access
