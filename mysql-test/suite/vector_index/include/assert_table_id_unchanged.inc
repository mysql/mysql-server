# Copyright 2026 Google LLC


--let $assert_text= Verify table_id is not changed
--let $assert_cond= [select table_id from information_schema.innodb_tables where name = "test/$table_name"] = $_table_id_
--let $table_id_check= `SELECT COUNT(*)=1 AND MIN(table_id)=$_table_id_ AS unchanged FROM information_schema.innodb_tables WHERE name="test/$table_name"`
--echo # table_id_unchanged=$table_id_check
--source include/assert.inc

--let $assert_text= Verify space_id is not changed
--let $assert_cond= [select space from information_schema.innodb_tables where name = "test/$table_name"] = $_space_id_
--let $space_id_check= `SELECT COUNT(*)=1 AND MIN(space)=$_space_id_ AS unchanged FROM information_schema.innodb_tables WHERE name="test/$table_name"`
--echo # space_id_unchanged=$space_id_check
--source include/assert.inc

