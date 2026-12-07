# Run once after upgrading/creating the indexes, then again after a restart
# with --upgrade=NONE. All names and values below come from the reused archive
# or are created explicitly by vector_dd_upgrade.test.
USE test;
SELECT table_name,index_name,index_type,column_name,non_unique
 FROM information_schema.statistics WHERE table_schema='test'
 AND table_name IN('t2_dynamic','upgraded_vectors')
 ORDER BY table_name,index_name,seq_in_index;
SELECT id,OCTET_LENGTH(c1) AS text_bytes,c2 FROM t2_dynamic;
SHOW CREATE TABLE upgraded_vectors;
--let $assert_text=The archived ordinary PRIMARY key retains its type and column
--let $assert_cond= `SELECT COUNT(*)=1 AND MIN(index_type)='BTREE' AND MIN(column_name)='id' AND MIN(non_unique)=0 FROM information_schema.statistics WHERE table_schema='test' AND table_name='t2_dynamic' AND index_name='PRIMARY'`
--source include/assert.inc
--let $assert_text=The archived AUTO_INCREMENT column remains ordinary integer metadata
--let $assert_cond= `SELECT data_type='int' AND is_nullable='NO' AND extra='auto_increment' FROM information_schema.columns WHERE table_schema='test' AND table_name='t2_dynamic' AND column_name='id'`
--source include/assert.inc
--let $assert_text=Upgrade preserves the archived longtext and instant-column default
--let $assert_cond= `SELECT COUNT(*)=1 AND MIN(id)=1 AND MIN(OCTET_LENGTH(c1))=8100 AND SUM(c2 IS NULL)=1 FROM t2_dynamic`
--source include/assert.inc
--let $assert_text=Both newly persisted vector indexes retain their vector type
--let $assert_cond= `SELECT COUNT(*)=2 AND MIN(index_type)='VECTOR' AND MAX(index_type)='VECTOR' AND MIN(column_name)='v' AND MAX(column_name)='v' FROM information_schema.statistics WHERE table_schema='test' AND table_name='upgraded_vectors' AND index_name IN('vi_second','vi_aux')`
--source include/assert.inc
# Check the backend discriminator and every persisted construction option too:
# a generic VECTOR index type and a successful ANN query cannot identify them.
--let $_upgrade_saved_qlog=$ENABLE_QUERY_LOG
--disable_query_log
--let $upgrade_ddl=query_get_value(SHOW CREATE TABLE upgraded_vectors, Create Table, 1)
--let $upgrade_ddl=escape('\,$upgrade_ddl)
eval SET @upgrade_ddl='$upgrade_ddl';
SET @expected_second='VECTOR INDEX `vi_second` (`v`) USING IVF_AUX_TABLE (distance=EUCLIDEAN, lists=2, encoding=sq8)';
SET @expected_aux='VECTOR INDEX `vi_aux` (`v`) USING IVF_AUX_TABLE (distance=EUCLIDEAN, lists=4, encoding=sq8)';
--let $assert_text=Second auxiliary algorithm, distance, list count and encoding survive in DD
--let $assert_cond= `SELECT LOCATE(@expected_second,@upgrade_ddl)>0`
--source include/assert.inc
--let $assert_text=Auxiliary-table algorithm, distance, list count and encoding survive in DD
--let $assert_cond= `SELECT LOCATE(@expected_aux,@upgrade_ddl)>0`
--source include/assert.inc
if ($_upgrade_saved_qlog)
{
  --enable_query_log
}
--let $assert_text=The new foreign key still refers to the upgraded ordinary key
--let $assert_cond= `SELECT COUNT(*)=1 AND MIN(referenced_table_name)='t2_dynamic' AND MIN(referenced_column_name)='id' FROM information_schema.key_column_usage WHERE constraint_schema='test' AND table_name='upgraded_vectors' AND constraint_name='upgraded_vectors_fk'`
--source include/assert.inc
--error ER_NO_REFERENCED_ROW_2
INSERT INTO upgraded_vectors VALUES(1001,99,TO_VECTOR('[1001,0,0]'));
--let $assert_text=Foreign-key rejection did not change the vector base population
--let $assert_cond= `SELECT COUNT(*)=1000 FROM upgraded_vectors`
--source include/assert.inc
SET explain_json_format_version=2;
SET vector_search_probes=4,vector_search_parallel=OFF;
SET @q=TO_VECTOR('[1,0,0]');
--let $ann_expected=1
--let $ann_query= SELECT id FROM upgraded_vectors FORCE INDEX(vi_second) ORDER BY VECTOR_DISTANCE(v,@q,'EUCLIDEAN') FETCH APPROXIMATE FIRST 5 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $assert_text=The second auxiliary index is the ANN source
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','vi_second') IS NOT NULL`
--source include/assert.inc
SELECT COUNT(*),COUNT(DISTINCT id) INTO @n,@unique_n FROM (
  SELECT id FROM upgraded_vectors FORCE INDEX(vi_second)
  ORDER BY VECTOR_DISTANCE(v,@q,'EUCLIDEAN') FETCH APPROXIMATE FIRST 5 ROWS ONLY
) AS candidates;
SELECT @n AS candidates,@unique_n AS distinct_candidates;
--let $assert_text=The second auxiliary index returns five distinct candidates after upgrade or reopen
--let $assert_cond= `SELECT @n=5 AND @unique_n=5`
--source include/assert.inc
--let $ann_query= SELECT id FROM upgraded_vectors FORCE INDEX(vi_aux) ORDER BY VECTOR_DISTANCE(v,@q,'EUCLIDEAN') FETCH APPROXIMATE FIRST 5 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $assert_text=The auxiliary-table index is the ANN source
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','vi_aux') IS NOT NULL`
--source include/assert.inc
SELECT COUNT(*),COUNT(DISTINCT id) INTO @n,@unique_n FROM (
  SELECT id FROM upgraded_vectors FORCE INDEX(vi_aux)
  ORDER BY VECTOR_DISTANCE(v,@q,'EUCLIDEAN') FETCH APPROXIMATE FIRST 5 ROWS ONLY
) AS candidates;
SELECT @n AS candidates,@unique_n AS distinct_candidates;
--let $assert_text=Auxiliary-table IVF returns five distinct candidates after upgrade or reopen
--let $assert_cond= `SELECT @n=5 AND @unique_n=5`
--source include/assert.inc
