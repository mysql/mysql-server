# Caller has $multi_parent_id and debug support. Values are mysqltest variables
# so they survive restart/crash; no runtime dictionary IDs enter result files.
--let $_multi_parent_hex= `SELECT LPAD(HEX($multi_parent_id),16,'0')`
SET SESSION debug='+d,skip_dd_table_access_check';
--let $_multi_aux_before= `SELECT COALESCE(GROUP_CONCAT(CONCAT(table_id,':',name) ORDER BY table_id SEPARATOR '|'),'') FROM information_schema.innodb_tables WHERE LEFT(name,LENGTH('test/vector_index_$_multi_parent_hex')+1)=CONCAT('test/vector_index_$_multi_parent_hex','_')`
--let $_multi_files_before= `SELECT COALESCE(GROUP_CONCAT(path ORDER BY path SEPARATOR '|'),'') FROM information_schema.innodb_datafiles WHERE LOCATE(CONCAT('test/vector_index_$_multi_parent_hex','_'),path)>0`
--let $_multi_dd_before= `SELECT COALESCE(GROUP_CONCAT(CONCAT(id,':',name) ORDER BY id SEPARATOR '|'),'') FROM mysql.tables WHERE LEFT(name,LENGTH('vector_index_$_multi_parent_hex')+1)=CONCAT('vector_index_$_multi_parent_hex','_')`
SET SESSION debug='-d,skip_dd_table_access_check';
