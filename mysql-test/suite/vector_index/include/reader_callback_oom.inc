--source include/have_debug.inc
--source suite/vector_index/include/have_ivf_aux_table.inc

--let $include_silent=1
--let $assert_text=Reader parallelism is not randomized by test mode
--let $assert_cond= `SELECT @@global.innodb_vector_tab_test_mode = 0`
--source include/assert.inc
# Reader workers use global DBUG defaults; serial execution uses this session's
# settings. Enable each hook in both scopes and restore both before retrying.
SET @reader_saved_global_debug=@@GLOBAL.debug;
SET @reader_saved_session_debug=@@SESSION.debug;
SET SESSION innodb_parallel_read_threads=4;
eval SET SESSION vector_search_probes=$reader_lists;
SET SESSION vector_search_max_neighbors=100;
SET SESSION vector_search_max_expansion_postings=0;
CREATE TABLE reader_callbacks (id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
SET SESSION cte_max_recursion_depth=5000;
eval INSERT INTO reader_callbacks WITH RECURSIVE n(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<$reader_rows)
 SELECT i,TO_VECTOR(CONCAT('[',i,',',MOD(i,17),',1]')) FROM n;
eval CREATE VECTOR INDEX vi ON reader_callbacks(v)
 USING IVF_AUX_TABLE(distance=EUCLIDEAN,lists=$reader_lists);
SET @q=TO_VECTOR('[10,10,1]');

# Failure while a worker owns pending page records must return an SQL error,
# not escape its thread/noexcept boundary or assert during Page_ctx cleanup.
--let $parallel=2
while ($parallel)
{
  --dec $parallel
  eval SET SESSION vector_search_parallel=$parallel;
  --let $phase=3
  while ($phase)
  {
    --let $hook=vector_tab_fail_distance_buffer
    if ($phase == 2)
    {
      --let $hook=vector_tab_fail_candidate_key
    }
    if ($phase == 1)
    {
      --let $hook=vector_tab_fail_collector
    }
    eval SET GLOBAL debug='+d,$hook';
    eval SET SESSION debug='+d,$hook';
    --error ER_GET_ERRMSG
    SELECT id FROM reader_callbacks FORCE INDEX(vi)
     ORDER BY VECTOR_DISTANCE(v,@q,'EUCLIDEAN') FETCH APPROXIMATE FIRST 10 ROWS ONLY;
    SET GLOBAL debug=@reader_saved_global_debug;
    SET SESSION debug=@reader_saved_session_debug;
    SELECT COUNT(*) INTO @found FROM
     (SELECT id FROM reader_callbacks FORCE INDEX(vi)
      ORDER BY VECTOR_DISTANCE(v,@q,'EUCLIDEAN') FETCH APPROXIMATE FIRST 10 ROWS ONLY) AS neighbors;
SELECT @found AS found;
    --let $assert_text=Callback allocation failure permits a successful retry
    --let $assert_cond= `SELECT @found = 10`
    --source include/assert.inc
    --dec $phase
  }
}
DROP TABLE reader_callbacks;
--let $include_silent=0
--echo Callback allocation failures return errors in serial and parallel scans
