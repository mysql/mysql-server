# Copyright 2026 Google LLC
# Caller supplies $table_name and controls logging. Compare survivor membership,
# not SQ8 tie order; scores and final order are covered by approx_syntax_basic.
# Optional $ddl_expected_ids and $ddl_expected_insert_ids describe the caller's
# fixture. They remain set across repeated checks; the caller clears them.
--let $check_index=`SELECT index_name FROM information_schema.innodb_vector_indexes WHERE table_name=CONCAT(DATABASE(),'.','$table_name')`
eval EXPLAIN FORMAT=JSON INTO @ddl_plan SELECT i FROM $table_name FORCE INDEX($check_index)
 WHERE j IS NOT NULL ORDER BY VECTOR_DISTANCE(j,STRING_TO_VECTOR('[1,2,3]'),'EUCLIDEAN') FETCH APPROXIMATE FIRST 10 ROWS ONLY;
SELECT JSON_SEARCH(@ddl_plan,'one','index_distance_scan') IS NOT NULL AS plan_uses_vector_distance_scan;
--let $assert_text=Online DDL leaves an eligible ANN plan
--let $assert_cond= `SELECT JSON_SEARCH(@ddl_plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
SET @ddl_before=(SELECT SUM(queries) FROM information_schema.innodb_vector_indexes);
eval SELECT GROUP_CONCAT(i ORDER BY i),COUNT(*) INTO @ddl_ids,@ddl_count FROM
 (SELECT i FROM $table_name FORCE INDEX($check_index) WHERE j IS NOT NULL
  ORDER BY VECTOR_DISTANCE(j,STRING_TO_VECTOR('[1,2,3]'),'EUCLIDEAN') FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
--let $assert_text=Online DDL preserves ten ANN candidates
let $assert_cond=
  [SELECT @ddl_count] = 10;
--source include/assert.inc
if ($ddl_expected_ids != '') {
  --let $assert_text=Online DDL preserves the fixture's original candidate identities
  let $assert_cond=
    [SELECT @ddl_ids IS NOT NULL] = 1 AND "[SELECT @ddl_ids]" = "$ddl_expected_ids";
  --source include/assert.inc
}
eval INSERT INTO $table_name(i,j) VALUES(1005,STRING_TO_VECTOR('[1,2,3]'));
eval SELECT COUNT(*),SUM(i=1005),MIN(d),GROUP_CONCAT(i ORDER BY i) INTO @ddl_count,@ddl_new,@ddl_distance,@ddl_insert_ids FROM
 (SELECT i,VECTOR_DISTANCE(j,STRING_TO_VECTOR('[1,2,3]'),'EUCLIDEAN') AS d
  FROM $table_name FORCE INDEX($check_index) WHERE j IS NOT NULL ORDER BY d FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
--let $ddl_exact_score= `SELECT @ddl_distance=0`
--let $assert_text=Online DDL preserves maintenance of new postings and exact score projection
let $assert_cond=
  [SELECT @ddl_count] = 10 AND [SELECT @ddl_new] = 1 AND $ddl_exact_score = 1;
--source include/assert.inc
if ($ddl_expected_insert_ids != '') {
  --let $assert_text=Insertion preserves the fixture's original candidate identities
  let $assert_cond=
    [SELECT @ddl_insert_ids IS NOT NULL] = 1 AND "[SELECT @ddl_insert_ids]" = "$ddl_expected_insert_ids";
  --source include/assert.inc
}
eval DELETE FROM $table_name WHERE i=1005;
eval SELECT GROUP_CONCAT(i ORDER BY i) INTO @ddl_after_ids FROM
 (SELECT i FROM $table_name FORCE INDEX($check_index) WHERE j IS NOT NULL
  ORDER BY VECTOR_DISTANCE(j,STRING_TO_VECTOR('[1,2,3]'),'EUCLIDEAN') FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
--let $assert_text=Deleting the inserted posting restores the original candidate set
let $assert_cond=
  [SELECT @ddl_after_ids IS NOT NULL AND @ddl_ids IS NOT NULL] = 1 AND
  "[SELECT @ddl_after_ids]" = "[SELECT @ddl_ids]";
--source include/assert.inc
--let $assert_text=All three integrity queries actually used ANN
let $assert_cond=
  [SELECT SUM(queries) FROM information_schema.innodb_vector_indexes] >=
  [SELECT @ddl_before] + 3;
--source include/assert.inc
--let $ddl_check=query_get_value(CHECK TABLE $table_name,Msg_text,1)
--let $assert_text=Online DDL preserves auxiliary-table structural integrity
--let $assert_cond= "$ddl_check"="OK"
--source include/assert.inc
