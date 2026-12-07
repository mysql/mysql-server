# Compare every auxiliary by parent prefix, including unpublished orphans.
SET SESSION debug='+d,skip_dd_table_access_check';
--let $assert_text= Auxiliary storage identities are unchanged
--let $assert_cond= `SELECT COALESCE(GROUP_CONCAT(CONCAT(table_id,':',name) ORDER BY table_id SEPARATOR '|'),'')='$_multi_aux_before' FROM information_schema.innodb_tables WHERE LEFT(name,LENGTH('test/vector_index_$_multi_parent_hex')+1)=CONCAT('test/vector_index_$_multi_parent_hex','_')`
--source include/assert.inc
--let $assert_text= Auxiliary datafile set is unchanged
--let $assert_cond= `SELECT COALESCE(GROUP_CONCAT(path ORDER BY path SEPARATOR '|'),'')='$_multi_files_before' FROM information_schema.innodb_datafiles WHERE LOCATE(CONCAT('test/vector_index_$_multi_parent_hex','_'),path)>0`
--source include/assert.inc
--let $assert_text= Auxiliary DD identities are unchanged
--let $assert_cond= `SELECT COALESCE(GROUP_CONCAT(CONCAT(id,':',name) ORDER BY id SEPARATOR '|'),'')='$_multi_dd_before' FROM mysql.tables WHERE LEFT(name,LENGTH('vector_index_$_multi_parent_hex')+1)=CONCAT('vector_index_$_multi_parent_hex','_')`
--source include/assert.inc
SET SESSION debug='-d,skip_dd_table_access_check';
