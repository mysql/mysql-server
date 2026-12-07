# $ann_query describes the operation on an explicit ANN subset. The separate
# $ann_check_query collects its actual output for assertions in the caller.
--let $ann_expected=1
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $assert_text=Each explicit ANN subset has its own access path
--let $assert_cond= `SELECT JSON_LENGTH(JSON_SEARCH(@plan,'all','index_distance_scan'))=$ann_searches`
--source include/assert.inc
SET @before=(SELECT SUM(queries) FROM information_schema.innodb_vector_indexes WHERE index_name IN ('vi','vi_other'));
eval $ann_check_query;
--let $assert_text=Each explicit ANN subset executes IVF_AUX_TABLE exactly once
--let $assert_cond= `SELECT SUM(queries)-@before=$ann_searches FROM information_schema.innodb_vector_indexes WHERE index_name IN ('vi','vi_other')`
--source include/assert.inc
