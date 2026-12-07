# Copyright 2026 Google LLC

# check table with no vector index
--eval CHECK TABLE $table_name QUICK FAST

--eval SELECT T.NAME, I.STATE, I.CORRUPTED  FROM information_schema.innodb_all_vector_indexes I JOIN information_schema.innodb_tables T ON I.table_id = T.table_id WHERE T.name = 'test/$table_name'

# Create vector index with all options
--eval CREATE VECTOR INDEX $index_name ON $table_name(j) USING IVF_AUX_TABLE(distance=EUCLIDEAN, encoding=SQ8, lists=10)

--eval SELECT T.NAME, I.STATE, I.CORRUPTED  FROM information_schema.innodb_all_vector_indexes I JOIN information_schema.innodb_tables T ON I.table_id = T.table_id WHERE T.name = 'test/$table_name'

# check table with vector index
--eval CHECK TABLE $table_name QUICK FAST

--eval SELECT T.NAME, I.STATE, I.CORRUPTED  FROM information_schema.innodb_all_vector_indexes I JOIN information_schema.innodb_tables T ON I.table_id = T.table_id WHERE T.name = 'test/$table_name'

# add new rows to table
--eval INSERT INTO $table_name (j) VALUES (string_to_vector('[2,3,4]'))
--eval INSERT INTO $table_name (j) VALUES (string_to_vector('[4,5,6]'))

# A disabled auxiliary index must not prevent base-row UPDATE/DELETE or undo.
# On the healthy cases this also checks that ordinary auxiliary undo still runs.
--disable_query_log
START TRANSACTION;
--eval UPDATE $table_name SET j=string_to_vector('[6,7,8]') WHERE i=1001
--eval UPDATE $table_name SET i=2001 WHERE i=1001
--eval DELETE FROM $table_name WHERE i=1002
ROLLBACK;
--enable_query_log

# check table with vector index after adding new rows
--eval CHECK TABLE $table_name QUICK FAST

--eval SELECT T.NAME, I.STATE, I.CORRUPTED  FROM information_schema.innodb_all_vector_indexes I JOIN information_schema.innodb_tables T ON I.table_id = T.table_id WHERE T.name = 'test/$table_name'

# clean up the index
--eval DROP INDEX $index_name ON $table_name

# check table after dropping vector index
--eval CHECK TABLE $table_name QUICK FAST

--eval SELECT T.NAME, I.STATE, I.CORRUPTED  FROM information_schema.innodb_all_vector_indexes I JOIN information_schema.innodb_tables T ON I.table_id = T.table_id WHERE T.name = 'test/$table_name'

# clean up the table
--eval DROP TABLE if exists $table_name
