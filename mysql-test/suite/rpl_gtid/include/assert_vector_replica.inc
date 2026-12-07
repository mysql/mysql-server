# The caller sets table, index and metric.
# Optional rpl_vector_expected_keys is the comma-separated, numerically sorted
# candidate set. It is cleared after use; final exact-distance reranking may
# change the order from the original auxiliary scorer.
--let $rpl_vector_limit=3
if ($rpl_vector_expected_keys != '') {
  --let $rpl_vector_limit=`SELECT 1+LENGTH('$rpl_vector_expected_keys')-LENGTH(REPLACE('$rpl_vector_expected_keys',',',''))`
}
eval EXPLAIN FORMAT=JSON INTO @rpl_plan SELECT i FROM $rpl_vector_table FORCE INDEX($rpl_vector_index) WHERE j IS NOT NULL ORDER BY VECTOR_DISTANCE(j,STRING_TO_VECTOR('[1,2,3]'),$rpl_vector_metric) FETCH APPROXIMATE FIRST $rpl_vector_limit ROWS ONLY;
--echo # Replicated index produces an ANN access plan
SELECT JSON_SEARCH(@rpl_plan,'one','index_distance_scan') IS NOT NULL;
--let $assert_text=Replicated index produces an ANN access plan
--let $rpl_assert_value= `SELECT JSON_SEARCH(@rpl_plan,'one','index_distance_scan') IS NOT NULL`
--let $assert_cond= $rpl_assert_value = 1
--source include/assert.inc
SET @rpl_queries=(SELECT COALESCE(SUM(queries),0) FROM information_schema.innodb_vector_indexes);
eval SELECT COUNT(*),COUNT(DISTINCT i),GROUP_CONCAT(i ORDER BY i) INTO @rpl_count,@rpl_distinct,@rpl_keys FROM (SELECT i FROM $rpl_vector_table FORCE INDEX($rpl_vector_index) WHERE j IS NOT NULL ORDER BY VECTOR_DISTANCE(j,STRING_TO_VECTOR('[1,2,3]'),$rpl_vector_metric) FETCH APPROXIMATE FIRST $rpl_vector_limit ROWS ONLY) hits;
--echo # Replicated index returns the requested number of distinct base rows
--let $assert_text=Replicated index returns the requested number of distinct base rows
let $assert_cond=
  [SELECT @rpl_count] = $rpl_vector_limit AND
  [SELECT @rpl_distinct] = $rpl_vector_limit;
--source include/assert.inc
if ($rpl_vector_expected_keys != '') {
  --echo # Replicated ANN retains the expected candidate identities
  --let $assert_text=Replicated ANN retains the expected candidate identities
  --let $assert_cond= "[SELECT @rpl_keys]" = "$rpl_vector_expected_keys"
  --source include/assert.inc
  --let $rpl_vector_expected_keys=
}
--let $assert_text=IVF_AUX_TABLE queries advance the auxiliary backend counter
--let $assert_cond= [SELECT COALESCE(SUM(queries),0)>@rpl_queries FROM information_schema.innodb_vector_indexes] = 1
--source include/assert.inc
# After restart IVF_AUX_TABLE loads on first access. Like Google's original restart
# check, inspect ready metadata after the ANN query has loaded the index.
--let $assert_text=Replicated IVF_AUX_TABLE metadata retains its table, name, type, metric and ready status
--let $rpl_assert_value= `SELECT COUNT(*)=1 AND MIN(index_type='TREE_SQ' AND dimension=3 AND state='INDEX_READY_TO_USE' AND dist_measure=IF('$rpl_vector_metric'='EUCLIDEAN','L2_SQUARED','$rpl_vector_metric') AND status='Ready') FROM information_schema.innodb_vector_indexes WHERE table_name=IF(LOCATE('.','$rpl_vector_table')>0,'$rpl_vector_table',CONCAT(DATABASE(),'.','$rpl_vector_table')) AND index_name='$rpl_vector_index'`
--let $assert_cond= $rpl_assert_value = 1
--source include/assert.inc
--let $rpl_check=query_get_value(CHECK TABLE $rpl_vector_table,Msg_text,1)
--let $assert_text=Replicated table and vector structures pass CHECK TABLE
--let $assert_cond= "$rpl_check"="OK"
--source include/assert.inc
