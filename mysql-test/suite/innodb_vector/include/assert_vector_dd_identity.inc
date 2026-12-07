SET SESSION debug='+d,skip_dd_table_access_check';
--let $assert_text= The logical vector index retains its explicit backend identity
--let $assert_cond= `SELECT COUNT(*)=1 AND SUM(i.type='VECTOR')=1 AND SUM(i.is_algorithm_explicit)=1 AND SUM(i.algorithm='IVF_AUX_TABLE')=1 FROM mysql.indexes i JOIN mysql.tables t ON t.id=i.table_id JOIN mysql.schemata s ON s.id=t.schema_id WHERE s.name='test' AND t.name IN ('dd_tab','dd_tab_renamed') AND i.name='vi'`
--source include/assert.inc
SET SESSION debug='-d,skip_dd_table_access_check';
