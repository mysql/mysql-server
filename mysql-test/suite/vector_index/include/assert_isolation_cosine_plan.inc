# Called on the connection whose snapshot is being tested; EXPLAIN does not
# create a base-table snapshot. RU/SERIALIZABLE use the common exact fallback.
EXPLAIN FORMAT=JSON INTO @isolation_plan SELECT id FROM t1 FORCE INDEX(vec_index)
 WHERE emb IS NOT NULL ORDER BY VECTOR_DISTANCE(emb,STRING_TO_VECTOR('[1.0, 2.0, 3.0]'),'COSINE'), id FETCH APPROXIMATE FIRST 15 ROWS ONLY;
--let $isolation_plan_uses_ann= `SELECT JSON_SEARCH(@isolation_plan,'one','index_distance_scan') IS NOT NULL`
--let $isolation_ann_expected= `SELECT @@transaction_isolation IN ('READ-COMMITTED','REPEATABLE-READ')`
--echo # isolation_plan_uses_ann=$isolation_plan_uses_ann expected=$isolation_ann_expected
--let $assert_text=Vector plan matches the current connection isolation level
--let $assert_cond= `SELECT (JSON_SEARCH(@isolation_plan,'one','index_distance_scan') IS NOT NULL)=(@@transaction_isolation IN ('READ-COMMITTED','REPEATABLE-READ'))`
--source include/assert.inc
