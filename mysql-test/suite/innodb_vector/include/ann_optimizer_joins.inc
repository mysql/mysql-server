# $ann_debug_checks selects fault injection / forced row-ID sorting.
# Callers enabling it must source have_debug.inc. Separate wrappers
# keep SQL and expected errors visible in results on both build types.
# MTR selects the optimizer. Do not source have_hypergraph.inc here.
--let $_ann_optimizer_joins_query_log= $ENABLE_QUERY_LOG
--let $_ann_optimizer_joins_result_log= $ENABLE_RESULT_LOG
SET @optimizer_before=@@optimizer_switch;
SET explain_json_format_version=2;
SET vector_search_probes=1,
    vector_search_parallel=OFF,vector_search_max_expansion_postings=1000000;
CREATE TABLE aj_docs(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO aj_docs WITH RECURSIVE seq(n) AS
 (SELECT 1 UNION ALL SELECT n+1 FROM seq WHERE n<1000)
 SELECT n,TO_VECTOR(CONCAT('[',IF(n<=10,n,100),',0,0]')) FROM seq;
eval CREATE VECTOR INDEX vi ON aj_docs(v)
 USING $ann_algorithm(distance=EUCLIDEAN,lists=1,encoding=SQ8);
CREATE TABLE aj_flags(id INT PRIMARY KEY,enabled INT NOT NULL);
INSERT INTO aj_flags SELECT id,id>3 FROM aj_docs;
CREATE TABLE aj_tags(id INT PRIMARY KEY,doc_id INT NOT NULL,
                    label VARCHAR(40) NOT NULL,KEY by_doc(doc_id));
INSERT INTO aj_tags SELECT id*10+1,id,CONCAT('doc',id,':tag1') FROM aj_docs;
INSERT INTO aj_tags SELECT id*10+2,id,CONCAT('doc',id,':tag2') FROM aj_docs;
INSERT INTO aj_tags SELECT id*10+3,id,CONCAT('doc',id,':tag3') FROM aj_docs;
ANALYZE TABLE aj_docs,aj_flags,aj_tags;
SET @q=TO_VECTOR('[0,0,0]');

# Reject the nearest three proposals in the joined table. LIMIT belongs after
# this lookup/filter, not just above the vector-table WHERE predicate.
--let $ann_expected=1
--let $ann_query= SELECT d.id FROM aj_docs d FORCE INDEX(vi) STRAIGHT_JOIN aj_flags f ON f.id=d.id WHERE f.enabled=1 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--let $assert_text= The ANN source must remain on the driving side of a nested loop
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','nested_loop') IS NOT NULL AND JSON_SEARCH(@plan,'one','hash') IS NULL`
--source include/assert.inc
SELECT GROUP_CONCAT(id ORDER BY id) INTO @ids FROM
 (SELECT d.id FROM aj_docs d FORCE INDEX(vi)
  STRAIGHT_JOIN aj_flags f ON f.id=d.id WHERE f.enabled=1
  ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY) hits;
--let $assert_text= Joined rejection must refill three surviving rows
let $assert_cond= "[SELECT @ids]" = "4,5,6";
--source include/assert.inc

# Legitimate fanout consumes LIMIT slots. Filesort must retain the fields from
# ALL joined tables, rather than restoring only the vector table's row.
--let $ann_query= SELECT d.id,t.id AS tid,t.label FROM aj_docs d FORCE INDEX(vi) STRAIGHT_JOIN aj_flags f ON f.id=d.id STRAIGHT_JOIN aj_tags t ON t.doc_id=d.id WHERE f.enabled=1 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 5 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
SET @sort_path=REPLACE(JSON_UNQUOTE(JSON_SEARCH(@plan,'one','sort')),
                       '.access_type','');
--let $assert_text= Final sorting wraps the survivor LIMIT above the complete join
--let $assert_cond= `SELECT JSON_EXTRACT(@plan,CONCAT(@sort_path,'.inputs[0].access_type'))='limit' AND JSON_EXTRACT(@plan,CONCAT(@sort_path,'.inputs[0].inputs[0].join_algorithm'))='nested_loop'`
--source include/assert.inc
SELECT COUNT(*),COUNT(DISTINCT did),COUNT(DISTINCT tid),
       SUM(label=CONCAT('doc',did,':tag',MOD(tid,10)))
 INTO @rows,@docs,@tags,@labels FROM
 (SELECT d.id AS did,t.id AS tid,t.label FROM aj_docs d FORCE INDEX(vi)
  STRAIGHT_JOIN aj_flags f ON f.id=d.id
  STRAIGHT_JOIN aj_tags t ON t.doc_id=d.id WHERE f.enabled=1
  ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 5 ROWS ONLY) hits;
--let $assert_text= Five joined rows from two documents retain five distinct inner rows and their payload
let $assert_cond=
  [SELECT @rows] = 5 AND
  [SELECT @docs] = 2 AND
  [SELECT @tags] = 5 AND
  [SELECT @labels] = 5;
--source include/assert.inc

START TRANSACTION;
UPDATE aj_docs SET v=TO_VECTOR('[0.5,0,0]') WHERE id=4;
SELECT COUNT(*),COUNT(DISTINCT tid) INTO @rows,@tags FROM
 (SELECT t.id AS tid FROM aj_docs d FORCE INDEX(vi)
  STRAIGHT_JOIN aj_flags f ON f.id=d.id
  STRAIGHT_JOIN aj_tags t ON t.doc_id=d.id WHERE f.enabled=1
  ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 5 ROWS ONLY) hits;
--let $assert_text= Repeated proposals must not duplicate fanout, or suppress legitimate fanout
let $assert_cond=
  [SELECT @rows] = 5 AND
  [SELECT @tags] = 5;
--source include/assert.inc
ROLLBACK;

# Re-execution reconstructs the iterator tree and its admission set. Check
# both the LIMIT and the joined predicate parameter, including inner payload.
PREPARE aj_stmt FROM
 'SELECT COUNT(*),COUNT(DISTINCT tid),SUM(label=CONCAT("doc",did,":tag",MOD(tid,10))) INTO @rows,@tags,@labels FROM
 (SELECT d.id AS did,t.id AS tid,t.label FROM aj_docs d FORCE INDEX(vi)
 STRAIGHT_JOIN aj_flags f ON f.id=d.id
 STRAIGHT_JOIN aj_tags t ON t.doc_id=d.id WHERE f.id>?
 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST ? ROWS ONLY) hits';
SET @threshold=3,@lim=5;
EXECUTE aj_stmt USING @threshold,@lim;
--let $assert_text= Prepared joined ANN preserves the first execution's fanout and payload
let $assert_cond=
  [SELECT @rows] = 5 AND
  [SELECT @tags] = 5 AND
  [SELECT @labels] = 5;
--source include/assert.inc
SET @threshold=5,@lim=8;
EXECUTE aj_stmt USING @threshold,@lim;
--let $assert_text= Prepared joined ANN resets admission and binds the new LIMIT and filter
let $assert_cond=
  [SELECT @rows] = 8 AND
  [SELECT @tags] = 8 AND
  [SELECT @labels] = 8;
--source include/assert.inc
if ($ann_debug_checks)
{
 # Exercise the alternate filesort representation, which stores every joined
 # row's row IDs and later refetches its fields instead of storing the fields.
 SET @aj_saved_debug=@@session.debug;
 SET SESSION debug='+d,filesort_force_sort_row_ids';
 SET optimizer_trace='enabled=on';
 EXECUTE aj_stmt USING @threshold,@lim;
 SELECT TRACE INTO @aj_trace FROM information_schema.optimizer_trace;
 SET optimizer_trace='enabled=off';
 SET SESSION debug=@aj_saved_debug;
 --let $assert_text= The forced filesort variant really uses row IDs
 --let $assert_cond= `SELECT LOCATE('rowid',@aj_trace)>0`
 --source include/assert.inc
 --let $assert_text= Row-ID filesort restores all inner-table rows and payloads
 let $assert_cond=
   [SELECT @rows] = 8 AND
   [SELECT @tags] = 8 AND
   [SELECT @labels] = 8;
 --source include/assert.inc
 SET @aj_saved_debug=NULL,@aj_trace=NULL;
}
DEALLOCATE PREPARE aj_stmt;

# A completed subquery's LIMIT must stay below the outer joined filter.
# All three nearest documents are disabled: the outer query returns zero,
# rather than requesting replacements from the ANN subquery.
SELECT COUNT(*) INTO @rows FROM
 (SELECT id FROM aj_docs FORCE INDEX(vi)
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY) hits
 JOIN aj_flags f ON f.id=hits.id WHERE f.enabled=1;
--let $assert_text= An outer filter must not refill a completed ANN subquery
let $assert_cond= [SELECT @rows] = 0;
--source include/assert.inc

# Inner-side ANN would restart for each outer row; keep ordinary access.
--let $ann_expected=0
--let $ann_query= SELECT d.id FROM aj_flags f STRAIGHT_JOIN aj_docs d FORCE INDEX(vi) ON d.id=f.id WHERE f.enabled=1 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc

if (`SELECT LOCATE('hypergraph_optimizer=off',@@optimizer_switch)>0`)
{
 --disable_query_log
 --disable_result_log
 # Compare complete join alternatives without forcing ANN. A broad driving
 # scan can benefit from early stopping; two exact PK lookups should not.
 --let $ann_expected=1
 --let $ann_query= SELECT d.id FROM aj_docs d STRAIGHT_JOIN aj_flags f ON f.id=d.id WHERE f.enabled=1 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
 --let $_ann_optimizer_joins_saved_include_silent= $include_silent
 --let $include_silent= 1
 --source suite/innodb_vector/include/ann_optimizer_plan.inc
 --let $include_silent= $_ann_optimizer_joins_saved_include_silent
 --let $_ann_optimizer_joins_saved_include_silent=
 --let $ann_expected=0
 --let $ann_query= SELECT d.id FROM aj_docs d STRAIGHT_JOIN aj_flags f ON f.id=d.id WHERE d.id IN(4,5) AND f.enabled=1 ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
 --let $_ann_optimizer_joins_saved_include_silent= $include_silent
 --let $include_silent= 1
 --source suite/innodb_vector/include/ann_optimizer_plan.inc
 --let $include_silent= $_ann_optimizer_joins_saved_include_silent
 --let $_ann_optimizer_joins_saved_include_silent=
 # ANN may drive the preserved side of a streaming outer join. Unmatched
 # driving rows and legitimate inner fanout must still reach the SQL LIMIT.
 --let $ann_expected=1
 --let $ann_query= SELECT d.id,f.id FROM aj_docs d FORCE INDEX(vi) LEFT JOIN aj_flags f ON f.id=d.id ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
 --let $_ann_optimizer_joins_saved_include_silent= $include_silent
 --let $include_silent= 1
 --source suite/innodb_vector/include/ann_optimizer_plan.inc
 --let $include_silent= $_ann_optimizer_joins_saved_include_silent
 --let $_ann_optimizer_joins_saved_include_silent=
 # Final sorting happens above the complete join, so it can use an inner
 # table's expression while the vector table still drives the candidate scan.
 --let $ann_expected=1
 --let $ann_query= SELECT d.id,t.id FROM aj_docs d FORCE INDEX(vi) STRAIGHT_JOIN aj_tags t ON t.doc_id=d.id ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN),t.id FETCH APPROXIMATE FIRST 3 ROWS ONLY
 --let $_ann_optimizer_joins_saved_include_silent= $include_silent
 --let $include_silent= 1
 --source suite/innodb_vector/include/ann_optimizer_plan.inc
 --let $include_silent= $_ann_optimizer_joins_saved_include_silent
 --let $_ann_optimizer_joins_saved_include_silent=
 # A materialized inner source is deliberately outside this extension.
 --let $ann_expected=0
 --let $ann_query= SELECT d.id FROM aj_docs d FORCE INDEX(vi) STRAIGHT_JOIN (SELECT id FROM aj_flags LIMIT 10) f ON f.id=d.id ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
 --let $_ann_optimizer_joins_saved_include_silent= $include_silent
 --let $include_silent= 1
 --source suite/innodb_vector/include/ann_optimizer_plan.inc
 --let $include_silent= $_ann_optimizer_joins_saved_include_silent
 --let $_ann_optimizer_joins_saved_include_silent=
}
if ($_ann_optimizer_joins_query_log)
{
  --enable_query_log
}
if ($_ann_optimizer_joins_result_log)
{
  --enable_result_log
}
--let $assert_text= The optimizer combination must remain unchanged
--let $assert_cond= `SELECT @optimizer_before=@@optimizer_switch`
--source include/assert.inc
DROP TABLE aj_tags,aj_flags,aj_docs;
SET @optimizer_before=NULL,@q=NULL,@plan=NULL,@sort_path=NULL,@ids=NULL,
    @rows=NULL,@docs=NULL,@tags=NULL,@labels=NULL,@threshold=NULL,@lim=NULL;
SET explain_json_format_version=DEFAULT;
SET vector_search_probes=DEFAULT,
    vector_search_parallel=DEFAULT,vector_search_max_expansion_postings=DEFAULT;
--let $_ann_optimizer_joins_query_log=
--let $_ann_optimizer_joins_result_log=
--echo # ANN joins: post-join admission, fanout, payload and fallback verified
