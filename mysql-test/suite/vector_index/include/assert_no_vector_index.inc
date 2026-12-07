# Copyright 2026 Google LLC

--eval SET SESSION debug='+d,skip_dd_table_access_check'

--let $cleanup_counts= `SELECT CONCAT((SELECT COUNT(*) FROM mysql.indexes WHERE name="$index_name"),',',(SELECT COUNT(*) FROM information_schema.innodb_vector_indexes WHERE index_name="$index_name"),',',(SELECT COUNT(*) FROM information_schema.innodb_all_vector_indexes WHERE table_id=$_vector_parent_id),',',(SELECT COUNT(*) FROM information_schema.innodb_tables WHERE name LIKE "test/vector_index_$_table_id_in_hex_%"),',',(SELECT COUNT(*) FROM information_schema.innodb_datafiles WHERE path LIKE "%test/vector_index_$_table_id_in_hex_%"),',',(SELECT COUNT(*) FROM mysql.tables WHERE name LIKE "vector_index_$_table_id_in_hex_%")) AS diagnostic_counts`
--echo # Remaining rows [mysql.indexes,vector_indexes,all_vector_indexes,aux_tables,datafiles,mysql.tables]=$cleanup_counts (all expected 0)

--let $assert_text= No trace in mysql.indexes should be present for the index
--let $assert_cond= [select count(*) FROM mysql.indexes WHERE name = "$index_name"] = 0
--source include/assert.inc

--let $assert_text= No trace in information_schema.innodb_vector_indexes
--let $assert_cond= [SELECT count(*) FROM information_schema.innodb_vector_indexes WHERE index_name = "$index_name"] = 0
--source include/assert.inc

--let $assert_text= No trace in information_schema.innodb_all_vector_indexes
--let $assert_cond= [SELECT count(*) FROM information_schema.innodb_all_vector_indexes WHERE table_id = $_vector_parent_id] = 0
--source include/assert.inc

--let $assert_text= No trace in information_schema.innodb_tables
--let $assert_cond= [SELECT count(*) FROM information_schema.innodb_tables where name like "test/vector_index_$_table_id_in_hex_%";] = 0
--source include/assert.inc

--let $assert_text= No trace in information_schema.innodb_datafiles
--let $assert_cond= [SELECT count(*) FROM information_schema.innodb_datafiles where path like "%test/vector_index_$_table_id_in_hex_%";] = 0
--source include/assert.inc

--let $assert_text= No auxiliary table remains in mysql.tables
--let $assert_cond= [SELECT count(*) FROM mysql.tables WHERE name LIKE "vector_index_$_table_id_in_hex_%"] = 0
--source include/assert.inc
