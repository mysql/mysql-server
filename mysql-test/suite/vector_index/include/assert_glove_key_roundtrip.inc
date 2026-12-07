# Inputs: $key_table, $key_index, $key_vector_column, $key_expected_id.
# Uses @value from the first GloVe row. Safe inside a transaction: no CHECK TABLE
# or other implicitly committing statement. Caller controls query logging.
eval EXPLAIN FORMAT=JSON INTO @key_plan SELECT id FROM $key_table FORCE INDEX($key_index) WHERE $key_vector_column IS NOT NULL ORDER BY VECTOR_DISTANCE($key_vector_column,@value,'EUCLIDEAN'),id FETCH APPROXIMATE FIRST 5 ROWS ONLY;
SELECT JSON_SEARCH(@key_plan,'one','index_distance_scan') IS NOT NULL AS plan_uses_vector_distance_scan;
--let $assert_text=Changed primary key remains eligible for ANN in $key_table
--let $assert_cond=`SELECT JSON_SEARCH(@key_plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
SET @key_before=(SELECT SUM(queries) FROM information_schema.innodb_vector_indexes);
eval SELECT COUNT(*),COUNT(DISTINCT id),SUM(id=$key_expected_id) INTO @key_n,@key_distinct,@key_hit FROM (SELECT id FROM $key_table FORCE INDEX($key_index) WHERE $key_vector_column IS NOT NULL ORDER BY VECTOR_DISTANCE($key_vector_column,@value,'EUCLIDEAN'),id FETCH APPROXIMATE FIRST 5 ROWS ONLY) hits;
--let $assert_text=ANN resolves the current primary-key bytes in $key_table
let $assert_cond=
  [SELECT @key_n] = 5 AND [SELECT @key_distinct] = 5 AND
  [SELECT @key_hit] = 1 AND
  [SELECT COALESCE(SUM(queries),0) FROM information_schema.innodb_vector_indexes] > [SELECT @key_before];
--source include/assert.inc
