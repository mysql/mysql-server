# Caller sets $tlp_metric; all candidates remain approximate.
SET @q=STRING_TO_VECTOR('[0.17,0.29,0.43]');
--let $parallel_mode=0
while ($parallel_mode < 2)
{
  eval SET SESSION vector_search_parallel=$parallel_mode;
  eval EXPLAIN FORMAT=JSON INTO @plan SELECT i FROM t1 FORCE INDEX(vec_index) WHERE j IS NOT NULL ORDER BY VECTOR_DISTANCE(j,@q,'$tlp_metric') FETCH APPROXIMATE FIRST 10 ROWS ONLY;
  SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL AS plan_uses_vector_distance_scan;
  --let $assert_text=TLP test executes an ANN plan
  --let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
  --source include/assert.inc
  SET @queries=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vec_index');
  eval SELECT COUNT(*),COUNT(DISTINCT i) INTO @n,@distinct FROM (SELECT i FROM t1 FORCE INDEX(vec_index) WHERE j IS NOT NULL ORDER BY VECTOR_DISTANCE(j,@q,'$tlp_metric') FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
  SELECT queries,state INTO @queries_after,@index_state FROM information_schema.innodb_vector_indexes WHERE index_name='vec_index';
  --let $index_state_ready= `SELECT @index_state='INDEX_READY_TO_USE'`
  --let $assert_text=Hierarchy returns ten distinct base rows
  let $assert_cond=
    [SELECT @n] = 10 AND [SELECT @distinct] = 10;
  --source include/assert.inc
  --let $assert_text=Hierarchy search advances the execution counter
  let $assert_cond=
    [SELECT @queries_after] > [SELECT @queries] AND $index_state_ready = 1;
  --source include/assert.inc
  --inc $parallel_mode
}
--let $check=query_get_value(CHECK TABLE t1,Msg_text,1)
  --echo # TLP auxiliary CHECK TABLE status=$check
--let $assert_text=Hierarchy auxiliary storage passes CHECK TABLE
--let $assert_cond= "$check"="OK"
--source include/assert.inc
