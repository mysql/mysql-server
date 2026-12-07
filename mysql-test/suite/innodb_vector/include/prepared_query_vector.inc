# Google's PR759 regression: PREPARE must not freeze the query vector.
# Input: $backend (IVF_AUX_TABLE). Four lists avoid stochastic training.
--disable_query_log
--disable_result_log
SET vector_search_parallel=OFF,vector_search_probes=4;
CREATE TABLE t(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO t VALUES (1,TO_VECTOR('[0,0,0]')),(2,TO_VECTOR('[10,0,0]')),
                     (3,TO_VECTOR('[20,0,0]')),(4,TO_VECTOR('[30,0,0]'));
if ($is_tab)
{
 # TAB requires at least 1000 training rows. Keep these far in a separate
 # coordinate so neither the intended nearest rows nor their x scale changes.
 INSERT INTO t WITH RECURSIVE n(i) AS
  (SELECT 1001 UNION ALL SELECT i+1 FROM n WHERE i<2000)
  SELECT i,TO_VECTOR('[0,100,0]') FROM n;
}
eval CREATE VECTOR INDEX vi ON t(v) USING $backend(distance=EUCLIDEAN,lists=4,encoding=SQ8);
SET @q=NULL;
PREPARE by_variable FROM 'SELECT id INTO @id FROM t FORCE INDEX(vi) WHERE id%2=0 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY';
PREPARE by_parameter FROM 'SELECT id INTO @id FROM t FORCE INDEX(vi) WHERE id%2=0 ORDER BY VECTOR_DISTANCE(v,?,EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY';
CREATE PROCEDURE nearest() SELECT id INTO @id FROM t FORCE INDEX(vi)
 WHERE id%2=0 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
# An execution error must not poison later executions of the same statement.
SET @q=TO_VECTOR('[0,0]');
--error ER_DIMENSION_UNSUPPORTED
EXECUTE by_variable;
--error ER_DIMENSION_UNSUPPORTED
EXECUTE by_parameter USING @q;
--error ER_DIMENSION_UNSUPPORTED
CALL nearest();
--let $iterative=0
while ($iterative <= 1)
{
 eval SET vector_search_max_expansion_postings=$iterative;
 # Google's prepared regression also covers empty/malformed byte strings.
 # Check reuse after each failure, without PREPARE or index reconstruction.
 --let $bad_input=0
 while ($bad_input < 2)
 {
  eval SET @q=IF($bad_input=0,'','abc');
  --error ER_TO_VECTOR_CONVERSION
  EXECUTE by_variable;
  --error ER_TO_VECTOR_CONVERSION
  EXECUTE by_parameter USING @q;
  --error ER_TO_VECTOR_CONVERSION
  CALL nearest();
  SET @q=TO_VECTOR('[10,0,0]');
  if ($is_tab)
  {
   SET @before_queries=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
  }
  SET @id=NULL;
  EXECUTE by_variable;
  --let $assert_text=User-variable ANN recovers after malformed query bytes
  --let $assert_cond= `SELECT @id=2`
  --source include/assert.inc
  SET @id=NULL;
  EXECUTE by_parameter USING @q;
  --let $assert_text=Bound-parameter ANN recovers after malformed query bytes
  --let $assert_cond= `SELECT @id=2`
  --source include/assert.inc
  SET @id=NULL;
  CALL nearest();
  --let $assert_text=Stored-procedure ANN recovers after malformed query bytes
  --let $assert_cond= `SELECT @id=2`
  --source include/assert.inc
  if ($is_tab)
  {
   --let $assert_text=All three recovered executions really use ANN
   --let $assert_cond= `SELECT queries-@before_queries=3 FROM information_schema.innodb_vector_indexes WHERE index_name='vi'`
   --source include/assert.inc
  }
  --inc $bad_input
 }
 --let $round=0
 while ($round < 3)
 {
  # Return to the first vector after changing it, without re-preparing.
  eval SET @q=TO_VECTOR(IF($round=1,'[30,0,0]','[10,0,0]'));
  eval SET @expected=IF($round=1,4,2);
  EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM t FORCE INDEX(vi)
   WHERE id%2=0 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 1 ROWS ONLY;
  --let $assert_text=Changing the query vector retains ANN eligibility
  --let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
  --source include/assert.inc
  if ($is_tab)
  {
   SET @before_queries=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
  }
  SET @id=NULL;
  EXECUTE by_variable;
  --let $assert_text=Prepared ANN uses the current user variable
  --let $assert_cond= `SELECT @id=@expected`
  --source include/assert.inc
  if ($is_tab)
  {
   --let $assert_text=User-variable execution uses ANN, not a stale exact fallback
   --let $assert_cond= `SELECT queries>@before_queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi'`
   --source include/assert.inc
   SET @before_queries=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
  }
  SET @id=NULL;
  EXECUTE by_parameter USING @q;
  --let $assert_text=Prepared ANN uses the current parameter value
  --let $assert_cond= `SELECT @id=@expected`
  --source include/assert.inc
  if ($is_tab)
  {
   --let $assert_text=Parameter execution uses ANN
   --let $assert_cond= `SELECT queries>@before_queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi'`
   --source include/assert.inc
   SET @before_queries=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
  }
  SET @id=NULL;
  CALL nearest();
  --let $assert_text=Stored procedure ANN uses the current query vector
  --let $assert_cond= `SELECT @id=@expected`
  --source include/assert.inc
  if ($is_tab)
  {
   --let $assert_text=Stored procedure execution uses ANN
   --let $assert_cond= `SELECT queries>@before_queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi'`
   --source include/assert.inc
  }
  --inc $round
 }
 --inc $iterative
}
DEALLOCATE PREPARE by_variable;
DEALLOCATE PREPARE by_parameter;
DROP PROCEDURE nearest;
DROP TABLE t;
SET vector_search_parallel=DEFAULT,vector_search_probes=DEFAULT,
    vector_search_max_expansion_postings=DEFAULT;
--enable_result_log
--enable_query_log
--echo Prepared query vectors are refreshed on every execution.
