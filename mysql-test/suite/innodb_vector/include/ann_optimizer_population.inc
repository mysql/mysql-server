# Google's iterative_index_scans builds 10000 rows before deleting most of
# them. Keep a real-DML exhaustion test in addition to sparse-list debug hooks.
SET @saved_cte=@@cte_max_recursion_depth,@saved_explain=@@explain_json_format_version;
SET cte_max_recursion_depth=10001,explain_json_format_version=2;
SET vector_search_probes=100,vector_search_parallel=OFF,
    vector_search_max_expansion_postings=1000000,vector_search_max_neighbors=20000;
CREATE TABLE ann_population(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO ann_population WITH RECURSIVE seq(n) AS
 (SELECT 1 UNION ALL SELECT n+1 FROM seq WHERE n<10000)
 SELECT n,TO_VECTOR(CONCAT('[',MOD(n,97)/96,',',MOD(n,101)/100,',',MOD(n,103)/102,']')) FROM seq;
eval CREATE VECTOR INDEX vi ON ann_population(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=100,encoding=SQ8);
SET @q=TO_VECTOR('[0.1,0.2,0.3]');
--let $ann_query=SELECT id FROM ann_population FORCE INDEX(vi) WHERE MOD(id,4)=0 AND MOD(id,3)=0 AND id<500 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY
--let $ann_expected=1
--source suite/innodb_vector/include/ann_optimizer_plan.inc
SET @before=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
eval SELECT COUNT(*) INTO @rows FROM ($ann_query) hits;
--let $assert_text=The initial 10000-row index supplies ten qualifying survivors
let $assert_cond= [SELECT @rows] = 10;
--source include/assert.inc
--let $assert_text=The population test actually executes IVF_AUX_TABLE before deletion
SET @after=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
--let $assert_cond= [SELECT @after] - [SELECT @before] = 1
--source include/assert.inc

# All lists and a finite budget larger than the initial population are used:
# these assertions test natural exhaustion, not quantization-dependent recall.
DELETE FROM ann_population WHERE MOD(id,10)<>0;
eval SELECT COUNT(*),COUNT(DISTINCT id),SUM(id) INTO @rows,@unique_rows,@sum FROM ($ann_query) hits;
--let $assert_text=Deleting ninety percent still returns all eight qualifying keys
let $assert_cond=
  [SELECT @rows] = 8 AND
  [SELECT @unique_rows] = 8 AND
  [SELECT @sum] = 2160;
--source include/assert.inc
DELETE FROM ann_population WHERE MOD(id,20)<>0;
--source suite/innodb_vector/include/ann_optimizer_plan.inc
SET @before=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
eval SELECT COUNT(*),COUNT(DISTINCT id),SUM(id) INTO @rows,@unique_rows,@sum FROM ($ann_query) hits;
--let $assert_text=Fewer than LIMIT qualifying rows terminate naturally after further deletion
let $assert_cond=
  [SELECT @rows] = 8 AND
  [SELECT @unique_rows] = 8 AND
  [SELECT @sum] = 2160;
--source include/assert.inc
--let $assert_text=Population shrink has not replaced ANN with ordinary access
SET @after=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
--let $assert_cond= [SELECT @after] - [SELECT @before] = 1
--source include/assert.inc

# Nine live rows in an index with 100 centroids necessarily leave many lists
# without a live posting. Do not rebuild the index after deleting the rows.
DELETE FROM ann_population WHERE MOD(id,1000)<>0 OR id=10000;
--let $ann_query=SELECT id FROM ann_population FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
eval SELECT COUNT(*),COUNT(DISTINCT id),SUM(id) INTO @rows,@unique_rows,@sum FROM ($ann_query) hits;
--let $assert_text=Real sparse lists return all nine live keys once and then EOF
let $assert_cond=
  [SELECT @rows] = 9 AND
  [SELECT @unique_rows] = 9 AND
  [SELECT @sum] = 45000;
--source include/assert.inc
DELETE FROM ann_population;
eval SELECT COUNT(*) INTO @rows FROM ($ann_query) hits;
--let $assert_text=An index whose live population is empty terminates with zero rows
let $assert_cond= [SELECT @rows] = 0;
--source include/assert.inc
DROP TABLE ann_population;
SET cte_max_recursion_depth=@saved_cte,explain_json_format_version=@saved_explain;
SET vector_search_probes=DEFAULT,vector_search_parallel=DEFAULT,
    vector_search_max_expansion_postings=DEFAULT,vector_search_max_neighbors=DEFAULT;
--echo # ANN population shrink: real deletes, sparse lists and natural EOF verified
