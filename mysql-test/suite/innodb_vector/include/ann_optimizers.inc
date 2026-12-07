# The MTR combination chooses the optimizer. Do not enable hypergraph here.
--let $_ann_optimizers_query_log= $ENABLE_QUERY_LOG
--let $_ann_optimizers_result_log= $ENABLE_RESULT_LOG
SET @optimizer_before=@@optimizer_switch;
SET explain_json_format_version=2;
SET vector_search_probes=1,
    vector_search_parallel=OFF,vector_search_max_expansion_postings=1000000;
CREATE TABLE ann_opt(id INT PRIMARY KEY,keep_row INT NOT NULL,
                    v VECTOR(3) NOT NULL, KEY ordinary(keep_row,id));
INSERT INTO ann_opt WITH RECURSIVE seq(n) AS
 (SELECT 1 UNION ALL SELECT n+1 FROM seq WHERE n<1000)
 SELECT n,MOD(n,2),TO_VECTOR(CONCAT('[',IF(n<=10,n,100),',0,0]')) FROM seq;
eval CREATE VECTOR INDEX vi ON ann_opt(v)
     USING $ann_algorithm(distance=EUCLIDEAN,lists=1,encoding=SQ8);
SET @q=TO_VECTOR('[0,0,0]');
ANALYZE TABLE ann_opt;

# Broad searches should choose ANN without a hint; a selective PK range
# should keep the ordinary lookup. This also exercises the LIMIT cost model.
--let $ann_expected=1
--let $ann_query= SELECT id FROM ann_opt ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $ann_expected=0
--let $ann_query= SELECT id FROM ann_opt WHERE id IN(1,2) ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc

EXPLAIN FORMAT=JSON INTO @plan
 SELECT id FROM ann_opt FORCE INDEX(vi)
 WHERE keep_row=1 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY;
SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL AS uses_ann_iterator;
--let $assert_text= Both optimizer combinations must actually choose ANN
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
SET @sort_path=REPLACE(JSON_UNQUOTE(JSON_SEARCH(@plan,'one','sort')),
                       '.access_type','');
SELECT JSON_EXTRACT(@plan,CONCAT(@sort_path,'.inputs[0].access_type'))='limit'
       AS sort_wraps_survivor_limit,
       JSON_EXTRACT(@plan,CONCAT(@sort_path,'.inputs[0].inputs[0].access_type'))='filter'
       AS survivor_limit_wraps_filter;
--let $assert_text= Real-distance sort must wrap the survivor LIMIT, which wraps WHERE
--let $assert_cond= `SELECT JSON_EXTRACT(@plan,CONCAT(@sort_path,'.inputs[0].access_type'))='limit' AND JSON_EXTRACT(@plan,CONCAT(@sort_path,'.inputs[0].inputs[0].access_type'))='filter'`
--source include/assert.inc
--echo # ANN applies WHERE before counting survivors and sorts real distances
SELECT id,VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d FROM ann_opt FORCE INDEX(vi)
 WHERE keep_row=1 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY;

--echo # Index exclusion retains the ordinary filtered result
SELECT id,VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d FROM ann_opt IGNORE INDEX(vi)
 WHERE keep_row=1 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY;

# FORCE INDEX FOR ORDER BY leaves the ordinary ref index eligible during
# join planning. Replacing that ref access must not remove keep_row=1.
--let $ann_expected=1
--let $ann_query= SELECT id FROM ann_opt FORCE INDEX FOR ORDER BY(vi) WHERE keep_row=1 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
if (`SELECT LOCATE('hypergraph_optimizer=off',@@optimizer_switch)>0`)
{
 --disable_query_log
 --disable_result_log
 --let $_ann_optimizers_saved_include_silent= $include_silent
 --let $include_silent= 1
 --source suite/innodb_vector/include/ann_optimizer_plan.inc
 --let $include_silent= $_ann_optimizers_saved_include_silent
 --let $_ann_optimizers_saved_include_silent=
 if ($_ann_optimizers_query_log)
 {
   --enable_query_log
 }
 if ($_ann_optimizers_result_log)
 {
   --enable_result_log
 }
}
--echo # Replacing ordinary ref access preserves its WHERE predicate
SELECT id FROM ann_opt FORCE INDEX FOR ORDER BY(vi)
 WHERE keep_row=1 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY;

# Bind query vectors at each execution, not at PREPARE time.
PREPARE ann_stmt FROM
 'SELECT id FROM ann_opt FORCE INDEX(vi) WHERE keep_row=1 ORDER BY VECTOR_DISTANCE(v,?,EUCLIDEAN) FETCH APPROXIMATE FIRST ? ROWS ONLY';
SET @k=3;
--echo # Prepared ANN rebinds its query vector
EXECUTE ann_stmt USING @q,@k;
SET @other_q=TO_VECTOR('[10,0,0]');
EXECUTE ann_stmt USING @other_q,@k;
DEALLOCATE PREPARE ann_stmt;

# No filter: the survivor LIMIT is directly above the scan. Also exercise
# reversed vector arguments, an ORDER BY alias and a stable metric variable.
--let $ann_expected=1
--let $ann_query= SELECT id,VECTOR_DISTANCE(@q,v,EUCLIDEAN) AS d FROM ann_opt FORCE INDEX(vi) ORDER BY d FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--echo # Unfiltered ANN also uses the shared survivor collector
SELECT id FROM ann_opt FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(@q,v,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY;
# EXPLAIN ANALYZE has runtime-dependent timing and iterator counters.
--disable_result_log
EXPLAIN ANALYZE SELECT id FROM ann_opt FORCE INDEX(vi)
 WHERE keep_row=1 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY;
if ($_ann_optimizers_result_log)
{
  --enable_result_log
}

# These query shapes need an ordinary row source even with FORCE INDEX.
--let $ann_expected=0
--let $ann_query= SELECT id FROM ann_opt FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 0 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $ann_query= SELECT id FROM ann_opt FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) DESC FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $ann_query= SELECT id FROM ann_opt FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) OFFSET 1 ROWS FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $ann_query= SELECT id FROM ann_opt FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN)
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $ann_query= SELECT DISTINCT keep_row,VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d FROM ann_opt FORCE INDEX(vi) ORDER BY d FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $ann_query= SELECT id FROM ann_opt FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@q,COSINE) FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $ann_query= SELECT id FROM ann_opt FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,v,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $ann_query= SELECT id FROM ann_opt IGNORE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc

# The InnoDB admission gate rejects repeated own-written PKs before either
# optimizer sees them; another posting must not consume a LIMIT slot.
START TRANSACTION;
UPDATE ann_opt SET v=TO_VECTOR('[0.5,0,0]') WHERE id=1;
--echo # Own updates still return three distinct survivors
SELECT id FROM ann_opt FORCE INDEX(vi) WHERE keep_row=1
 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY;
ROLLBACK;
--source suite/innodb_vector/include/ann_optimizer_mvcc.inc

# A nullable vector index is incomplete unless WHERE rejects NULL for that
# vector itself. A condition on a different non-NULL column proves nothing.
DROP INDEX vi ON ann_opt;
ALTER TABLE ann_opt MODIFY v VECTOR(3) NULL;
eval CREATE VECTOR INDEX vi ON ann_opt(v)
     USING $ann_algorithm(distance=EUCLIDEAN,lists=1,encoding=SQ8);
INSERT INTO ann_opt VALUES(1001,1,NULL);
--let $ann_expected=0
--let $ann_query= SELECT id FROM ann_opt FORCE INDEX(vi) WHERE keep_row=1 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $ann_expected=1
--let $ann_query= SELECT id FROM ann_opt FORCE INDEX(vi) WHERE keep_row=1 AND v IS NOT NULL ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc

# Legacy EXPLAIN also identifies the vector access, rather than claiming ALL.
if (`SELECT LOCATE('hypergraph_optimizer=off',@@optimizer_switch)>0`)
{
 --disable_query_log
 --disable_result_log
 SET explain_json_format_version=1;
 --let $_ann_optimizers_saved_include_silent= $include_silent
 --let $include_silent= 1
 --source suite/innodb_vector/include/ann_optimizer_plan.inc
 --let $include_silent= $_ann_optimizers_saved_include_silent
 --let $_ann_optimizers_saved_include_silent=
 SET explain_json_format_version=2;
 if ($_ann_optimizers_query_log)
 {
   --enable_query_log
 }
 if ($_ann_optimizers_result_log)
 {
   --enable_result_log
 }
}

# ANN on the inner side would reopen the search for each driving row. Keep
# ordinary access there, even when the vector index is explicitly forced.
if (`SELECT LOCATE('hypergraph_optimizer=off',@@optimizer_switch)>0`)
{
 --let $ann_expected=0
 --let $ann_query= SELECT a.id FROM ann_opt b STRAIGHT_JOIN ann_opt a FORCE INDEX(vi) ON a.id=b.id WHERE a.v IS NOT NULL ORDER BY VECTOR_DISTANCE(a.v,@q,'EUCLIDEAN') FETCH APPROXIMATE FIRST 3 ROWS ONLY
 --disable_query_log
 --disable_result_log
 --let $_ann_optimizers_saved_include_silent= $include_silent
 --let $include_silent= 1
 --source suite/innodb_vector/include/ann_optimizer_plan.inc
 --let $include_silent= $_ann_optimizers_saved_include_silent
 --let $_ann_optimizers_saved_include_silent=
 if ($_ann_optimizers_query_log)
 {
   --enable_query_log
 }
 if ($_ann_optimizers_result_log)
 {
   --enable_result_log
 }
}
--let $assert_text= The scenario must not change the selected optimizer
SELECT @optimizer_before=@@optimizer_switch AS optimizer_switch_unchanged;
--let $assert_cond= `SELECT @optimizer_before=@@optimizer_switch`
--source include/assert.inc
DROP TABLE ann_opt;
SET @plan=NULL,@sort_path=NULL,@q=NULL,@other_q=NULL,@metric=NULL,@k=NULL,@optimizer_before=NULL;
SET explain_json_format_version=DEFAULT;
SET vector_search_probes=DEFAULT,
    vector_search_parallel=DEFAULT,vector_search_max_expansion_postings=DEFAULT;
--let $_ann_optimizers_result_log=
--let $_ann_optimizers_query_log=
