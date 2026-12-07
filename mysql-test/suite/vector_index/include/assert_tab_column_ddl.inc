# Inputs: $ddl_vector_column is the current name in csqlvectorddls.t1.
SELECT COUNT(*) AS base_rows,
       (SELECT COUNT(*) FROM information_schema.innodb_vector_indexes
        WHERE table_name='csqlvectorddls.t1' AND index_name='t1_vector_index') AS vector_index_rows
FROM t1;
--let $assert_text=Indexed column rename or metadata change retains all rows and one index
--let $assert_cond= `SELECT (SELECT COUNT(*) FROM t1)=1536 AND (SELECT COUNT(*) FROM information_schema.innodb_vector_indexes WHERE table_name='csqlvectorddls.t1' AND index_name='t1_vector_index')=1`
--source include/assert.inc
eval UPDATE t1 SET $ddl_vector_column=STRING_TO_VECTOR('[7,8,9]') WHERE id=1;
eval SELECT HEX($ddl_vector_column) AS vector_bytes FROM t1 WHERE id=1;
--let $assert_text=DML after metadata change writes the expected vector bytes
--let $assert_cond= `SELECT HEX($ddl_vector_column)=HEX(STRING_TO_VECTOR('[7,8,9]')) FROM t1 WHERE id=1`
--source include/assert.inc
--let $shape_label=Index remains usable after column metadata change
--let $shape_query=SELECT id FROM t1 FORCE INDEX(t1_vector_index) WHERE $ddl_vector_column IS NOT NULL ORDER BY VECTOR_DISTANCE($ddl_vector_column,STRING_TO_VECTOR('[7,8,9]'),'EUCLIDEAN') FETCH APPROXIMATE FIRST 5 ROWS ONLY
--let $shape_ann=1
--source suite/vector_index/include/assert_tab_query_shape.inc
SELECT state AS vector_index_state FROM information_schema.innodb_vector_indexes
WHERE table_name='csqlvectorddls.t1' AND index_name='t1_vector_index';
--let $assert_text=First DML and ANN access load the reopened partitioner successfully
--let $assert_cond= `SELECT COUNT(*)=1 FROM information_schema.innodb_vector_indexes WHERE table_name='csqlvectorddls.t1' AND index_name='t1_vector_index' AND state='INDEX_READY_TO_USE'`
--source include/assert.inc
--let $ddl_check=query_get_value(CHECK TABLE t1,Msg_text,1)
--let $assert_text=Column metadata change preserves auxiliary structural integrity
--let $assert_cond= "$ddl_check"="OK"
--echo # CHECK TABLE status=$ddl_check
--source include/assert.inc
