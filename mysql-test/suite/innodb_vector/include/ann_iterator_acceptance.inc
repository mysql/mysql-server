# $ann_debug_checks selects fault injection / forced row-ID sorting.
# Callers enabling it must source have_debug.inc. Separate wrappers
# keep SQL and expected errors visible in results on both build types.
# Inputs: $ann_algorithm. Exercise the InnoDB own-key
# set through real ANN scans, including independent aliases and timing wrappers.
--let $_ann_accept_result_log= $ENABLE_RESULT_LOG
--let $_ann_accept_query_log= $ENABLE_QUERY_LOG
SET vector_search_probes=4,
    vector_search_max_expansion_postings=1000000,vector_search_max_neighbors=128,
    vector_search_parallel=OFF;
SET @q=TO_VECTOR('[0,0,0]');
CREATE TABLE ann_accept(
  id INT NOT NULL,label VARCHAR(100) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  v VECTOR(3) NOT NULL,w VECTOR(3) NOT NULL,
  PRIMARY KEY(id,label));
INSERT INTO ann_accept VALUES
 (1,REPEAT('a',80),TO_VECTOR('[0,0,0]'),TO_VECTOR('[30,0,0]')),
 (2,'b',TO_VECTOR('[10,0,0]'),TO_VECTOR('[20,0,0]')),
 (3,REPEAT('c',80),TO_VECTOR('[20,0,0]'),TO_VECTOR('[10,0,0]')),
 (4,'d',TO_VECTOR('[30,0,0]'),TO_VECTOR('[0,0,0]'));
# TAB needs enough training rows. Keep them far from all four intended hits.
INSERT INTO ann_accept WITH RECURSIVE n(i) AS
 (SELECT 1001 UNION ALL SELECT i+1 FROM n WHERE i<2000)
 SELECT i,'far',TO_VECTOR('[0,1000,0]'),TO_VECTOR('[0,1000,0]') FROM n;
eval CREATE VECTOR INDEX vi ON ann_accept(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=4);
eval CREATE VECTOR INDEX wi ON ann_accept(w) USING $ann_algorithm(distance=EUCLIDEAN,lists=4);
CREATE TABLE ann_accept_fanout(id INT NOT NULL,n INT NOT NULL,KEY(id));
INSERT INTO ann_accept_fanout VALUES(1,0),(1,1),(2,0),(2,1),(3,0),(3,1),(4,0),(4,1);

EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM ann_accept FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY;
SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL AS direct_scan_uses_ann;
--let $assert_text=The direct iterator test uses ANN
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
# EXPLAIN ANALYZE timing/counter text varies by runtime; retain the execution
# coverage while suppressing only that unstable diagnostic output.
--disable_result_log
EXPLAIN ANALYZE SELECT id FROM ann_accept FORCE INDEX(vi)
 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY;
if ($_ann_accept_result_log)
{
  --enable_result_log
}
EXPLAIN FORMAT=JSON INTO @plan SELECT a.id,f.n FROM ann_accept a FORCE INDEX(vi)
 STRAIGHT_JOIN ann_accept_fanout f ON f.id=a.id WHERE a.id%2=0
 ORDER BY VECTOR_DISTANCE(a.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY;
SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL AS joined_scan_uses_ann;
--let $assert_text=The joined profiling test also uses ANN
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
--disable_result_log
EXPLAIN ANALYZE SELECT a.id,f.n FROM ann_accept a FORCE INDEX(vi)
 STRAIGHT_JOIN ann_accept_fanout f ON f.id=a.id WHERE a.id%2=0
 ORDER BY VECTOR_DISTANCE(a.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY;
if ($_ann_accept_result_log)
{
  --enable_result_log
}
--let $assert_text=Filtering and fanout retain four outputs from two vector rows
SELECT COUNT(*),COUNT(DISTINCT id),MIN(id),MAX(id)
INTO @fanout_rows,@fanout_ids,@fanout_min,@fanout_max
FROM (SELECT a.id,f.n FROM ann_accept a FORCE INDEX(vi)
      STRAIGHT_JOIN ann_accept_fanout f ON f.id=a.id WHERE a.id%2=0
      ORDER BY VECTOR_DISTANCE(a.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
let $assert_cond=
  [SELECT @fanout_rows] = 4 AND
  [SELECT @fanout_ids] = 2 AND
  [SELECT @fanout_min] = 2 AND
  [SELECT @fanout_max] = 4;
--source include/assert.inc

# Keep the original cross-join timing-wrapper coverage as well. The traditional
# extension deliberately supports only inner ref/eq_ref lookups; this broader
# shape belongs to hypergraph and must not silently disappear from its tests.
--let $accept_hypergraph= `SELECT FIND_IN_SET('hypergraph_optimizer=on',@@optimizer_switch)>0`
if ($accept_hypergraph)
{
  --disable_query_log
  --disable_result_log
  CREATE TABLE ann_accept_cross(n INT PRIMARY KEY);
  INSERT INTO ann_accept_cross VALUES(0),(1);
  EXPLAIN FORMAT=JSON INTO @plan SELECT a.id,f.n FROM ann_accept a FORCE INDEX(vi)
   STRAIGHT_JOIN ann_accept_cross f ON TRUE WHERE a.id%2=0
   ORDER BY VECTOR_DISTANCE(a.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY;
  --let $assert_text=Hypergraph retains the original cross-join ANN coverage
  SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL AS cross_join_uses_ann;
  --let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
  --let $_ann_accept_saved_include_silent= $include_silent
  --let $include_silent= 1
  --source include/assert.inc
  --let $include_silent= $_ann_accept_saved_include_silent
  --let $_ann_accept_saved_include_silent=
  EXPLAIN ANALYZE SELECT a.id,f.n FROM ann_accept a FORCE INDEX(vi)
   STRAIGHT_JOIN ann_accept_cross f ON TRUE WHERE a.id%2=0
   ORDER BY VECTOR_DISTANCE(a.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY;
  --let $assert_text=Cross-join fanout keeps four outputs from two vector rows
  SELECT COUNT(*),COUNT(DISTINCT id),MIN(id),MAX(id)
  INTO @cross_rows,@cross_ids,@cross_min,@cross_max
  FROM (SELECT a.id,f.n FROM ann_accept a FORCE INDEX(vi)
        STRAIGHT_JOIN ann_accept_cross f ON TRUE WHERE a.id%2=0
        ORDER BY VECTOR_DISTANCE(a.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  let $assert_cond=
    [SELECT @cross_rows] = 4 AND
    [SELECT @cross_ids] = 2 AND
    [SELECT @cross_min] = 2 AND
    [SELECT @cross_max] = 4;
  --let $_ann_accept_saved_include_silent= $include_silent
  --let $include_silent= 1
  --source include/assert.inc
  --let $include_silent= $_ann_accept_saved_include_silent
  --let $_ann_accept_saved_include_silent=
  DROP TABLE ann_accept_cross;
  if ($_ann_accept_query_log)
  {
    --enable_query_log
  }
  if ($_ann_accept_result_log)
  {
    --enable_result_log
  }
}

# Both subqueries visit the same PKs through different indexes and columns.
# Sharing an accepted set would incorrectly suppress one subquery's results.
EXPLAIN FORMAT=JSON INTO @plan SELECT a.id,b.id FROM
 (SELECT id FROM ann_accept FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) a
 CROSS JOIN
 (SELECT id FROM ann_accept FORCE INDEX(wi) ORDER BY VECTOR_DISTANCE(w,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) b;
SELECT COALESCE(JSON_LENGTH(JSON_SEARCH(@plan,'all','index_distance_scan')),0)
       AS ann_scans_in_plan;
--let $assert_text=Both independent subqueries use their own ANN index
--let $assert_cond= `SELECT COALESCE(JSON_LENGTH(JSON_SEARCH(@plan,'all','index_distance_scan')),0)=2`
--source include/assert.inc
SELECT COUNT(*),COUNT(DISTINCT a.id),COUNT(DISTINCT b.id),SUM(a.id=b.id)
INTO @join_rows,@left_ids,@right_ids,@matching_ids
FROM (SELECT id FROM ann_accept FORCE INDEX(vi)
      ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) a
CROSS JOIN
     (SELECT id FROM ann_accept FORCE INDEX(wi)
      ORDER BY VECTOR_DISTANCE(w,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) b;
--let $assert_text=Overlapping PKs in independent scans are not deduplicated across scans
let $assert_cond=
  [SELECT @join_rows] = 16 AND
  [SELECT @left_ids] = 4 AND
  [SELECT @right_ids] = 4 AND
  [SELECT @matching_ids] = 4;
--source include/assert.inc

# Force own-written visible versions so allocation hooks exercise the set.
START TRANSACTION;
UPDATE ann_accept SET label=CONCAT(label,'x') WHERE id<=4;
PREPARE accept_ps FROM 'SELECT COUNT(*),SUM(id) INTO @hits,@sum FROM (SELECT id FROM ann_accept FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits';
if ($ann_debug_checks)
{
  SET @saved_debug=@@session.debug;
  --let $allocation=1
  while ($allocation <= 2)
  {
    --let $allocation_hook=vector_candidate_key_alloc_fail
    if ($allocation == 2)
    {
      --let $allocation_hook=vector_candidate_accept_alloc_fail
    }
    # Fail only after a first key has been accepted, so re-execution must
    # discard real partial state rather than merely recover an empty cursor.
    eval SET SESSION debug='+d,$allocation_hook';
    --error ER_OUT_OF_RESOURCES
    EXECUTE accept_ps;
    SET SESSION debug=@saved_debug;
    EXECUTE accept_ps;
    --let $assert_text=Allocation failure does not leave accepted keys in the next execution
    let $assert_cond=
      [SELECT @hits] = 4 AND
      [SELECT @sum] = 10;
    --source include/assert.inc
    --inc $allocation
  }
}
EXECUTE accept_ps;
EXECUTE accept_ps;
--let $assert_text=Repeated execution starts with an empty accepted set
let $assert_cond=
  [SELECT @hits] = 4 AND
  [SELECT @sum] = 10;
--source include/assert.inc
DEALLOCATE PREPARE accept_ps;
ROLLBACK;

# Cancel after a candidate has survived. A fresh execution of the same prepared
# statement must not inherit its predecessor's accepted-key set. SLEEP is only
# a synchronization point: the controller kills the query as soon as it sleeps.
connect (ann_cancel,localhost,root,,test);
--let $ann_cancel_id= `SELECT CONNECTION_ID()`
SET vector_search_probes=4,
    vector_search_max_expansion_postings=1000000,vector_search_max_neighbors=128,
    vector_search_parallel=OFF;
START TRANSACTION;
UPDATE ann_accept SET label=CONCAT(label,'x') WHERE id<=4;
SET @q=TO_VECTOR('[0,0,0]'),@pause=1;
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM ann_accept FORCE INDEX(vi)
 WHERE id<>2 OR @pause=0 OR SLEEP(300)=0
 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY;
SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL AS cancellation_probe_uses_ann;
--let $assert_text=The cancellation probe really uses ANN
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
PREPARE cancel_ps FROM 'SELECT COUNT(*),SUM(id) INTO @hits,@sum FROM (SELECT id FROM ann_accept FORCE INDEX(vi) WHERE id<>2 OR @pause=0 OR SLEEP(300)=0 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits';
--send EXECUTE cancel_ps
connection default;
--let $wait_condition= SELECT COUNT(*)=1 FROM information_schema.processlist WHERE id=$ann_cancel_id AND state='User sleep'
--source include/wait_condition.inc
--replace_result $ann_cancel_id <connection_id>
eval KILL QUERY $ann_cancel_id;
connection ann_cancel;
--error ER_QUERY_INTERRUPTED
--reap
SET @pause=0;
EXECUTE cancel_ps;
--let $assert_text=Cancellation does not leave accepted keys in the next execution
let $assert_cond=
  [SELECT @hits] = 4 AND
  [SELECT @sum] = 10;
--source include/assert.inc
DEALLOCATE PREPARE cancel_ps;
ROLLBACK;
disconnect ann_cancel;
connection default;
DROP TABLE ann_accept_fanout,ann_accept;
SET vector_search_probes=DEFAULT,
    vector_search_max_expansion_postings=DEFAULT,vector_search_max_neighbors=DEFAULT,
    vector_search_parallel=DEFAULT;
--let $_ann_accept_result_log=
--let $_ann_accept_query_log=
--echo # ANN iterator ownership, independent scans, profiling and re-execution verified
