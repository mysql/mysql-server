# Caller supplies a SELECT and whether it must use the ANN iterator.
eval EXPLAIN FORMAT=JSON INTO @plan $ann_query;
eval SELECT (JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL) = $ann_expected
     AS selected_ann_path_matches_expectation;
--let $assert_text= The selected access path must match the query's ANN eligibility
--let $assert_cond= `SELECT (JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL) = $ann_expected`
--source include/assert.inc
