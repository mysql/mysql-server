# Inputs: $shape_query is a SELECT without a trailing semicolon;
# $shape_ann is 0/1; $shape_label identifies the case in assertion failures.
# Caller must enter with query and result logging enabled. Raw ANN candidate
# rows can contain ties and approximate scores, so this helper suppresses only
# the result rows for its actual search and restores result logging afterward.
# The aggregate counter covers subqueries against either indexed table.
# Traditional EXPLAIN of a constant VECTOR row can emit the known UTF-8
# diagnostic while formatting the plan. This test checks access eligibility,
# not those diagnostics; keep the SQL visible and inspect the captured plan.
--disable_result_log
eval EXPLAIN FORMAT=JSON INTO @shape_plan $shape_query;
--enable_result_log
--let $shape_plan_access= `SELECT JSON_SEARCH(@shape_plan,'one','index_distance_scan') IS NOT NULL`
--let $assert_text=$shape_label plan eligibility
let $assert_cond= $shape_plan_access = $shape_ann;
--source include/assert.inc
SET @shape_before=(SELECT COALESCE(SUM(queries),0) FROM information_schema.innodb_vector_indexes);
# Raw ANN candidates may include tied IDs and approximate scores. Keep the
# scenario SQL visible while suppressing only this candidate/result rowset.
--disable_result_log
eval $shape_query;
--enable_result_log
--let $shape_query_executed= `SELECT COALESCE(SUM(queries),0)>@shape_before FROM information_schema.innodb_vector_indexes`
--let $assert_text=$shape_label actual ANN execution
let $assert_cond= $shape_query_executed = $shape_ann;
--source include/assert.inc
