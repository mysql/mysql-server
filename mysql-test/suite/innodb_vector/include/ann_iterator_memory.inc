# Inputs: $ann_algorithm. Check the InnoDB own-key set, independently of backend
# heap memory. Long PKs make omitted string-byte instrumentation visible.
SET @ann_memory_event='memory/innodb/vector_own_keys';
SELECT ENABLED INTO @ann_memory_enabled FROM performance_schema.setup_instruments
 WHERE NAME=@ann_memory_event;
--let $assert_text=The ANN accepted-key memory instrument is registered
let $assert_cond=
  [SELECT COUNT(*) FROM performance_schema.setup_instruments WHERE NAME=@ann_memory_event] = 1;
--source include/assert.inc
UPDATE performance_schema.setup_instruments SET ENABLED='YES'
 WHERE NAME=@ann_memory_event;
SELECT THREAD_ID INTO @ann_memory_thread FROM performance_schema.threads
 WHERE PROCESSLIST_ID=CONNECTION_ID();

# Use an ASCII VARCHAR supported by IVF_AUX_TABLE. The collector still stores
# the encoded primary-key bytes; this test does not require a VARBINARY SQL
# column (which IVF_AUX_TABLE deliberately does not support).
CREATE TABLE ann_memory(id INT NOT NULL,
 pk VARCHAR(512) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
 v VECTOR(3) NOT NULL, touched INT NOT NULL DEFAULT 0, PRIMARY KEY(id,pk));
INSERT INTO ann_memory(id,pk,v) WITH RECURSIVE n(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<1000)
 SELECT i,REPEAT(CHAR(65+MOD(i,26)),512),TO_VECTOR(CONCAT('[',i,',0,0]')) FROM n;
eval CREATE VECTOR INDEX vi ON ann_memory(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=1);
SET vector_search_probes=1,
 vector_search_max_neighbors=1000,vector_search_max_expansion_postings=1000000,
 vector_search_parallel=OFF;
SET @q=TO_VECTOR('[0,0,0]');
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM ann_memory FORCE INDEX(vi)
 WHERE MOD(id,100)=0 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
--let $assert_text=The memory check exercises an ANN scan with a selective SQL filter
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc

# Calibrate the empty-set lifecycle with an ANN scan whose RR snapshot cannot
# see any base rows. The index has already been trained and populated once;
# delete its rows, pin the empty snapshot, then repopulate from another session.
# Both this scan and the visible-snapshot scan below use the same query and
# exercise prepare_nn_scan plus scan cleanup. This accounts for STL-specific
# empty unordered_set allocations without masking per-candidate key storage.
--connect(ann_memory_writer,localhost,root,,test)
--connection default
DELETE FROM ann_memory;
COMMIT;
SELECT @@session.transaction_isolation INTO @ann_memory_saved_isolation;
SET SESSION transaction_isolation='REPEATABLE-READ';
START TRANSACTION WITH CONSISTENT SNAPSHOT;
--connection ann_memory_writer
INSERT INTO ann_memory(id,pk,v) WITH RECURSIVE n(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<1000)
 SELECT i,REPEAT(CHAR(65+MOD(i,26)),512),TO_VECTOR(CONCAT('[',i,',0,0]')) FROM n;
COMMIT;
--connection default
SELECT COALESCE(SUM(COUNT_ALLOC),0),
       COALESCE(SUM(SUM_NUMBER_OF_BYTES_ALLOC),0)
INTO @ann_memory_empty_alloc_before,@ann_memory_empty_bytes_before
FROM performance_schema.memory_summary_by_thread_by_event_name
WHERE THREAD_ID=@ann_memory_thread AND EVENT_NAME=@ann_memory_event;
SELECT COUNT(*) INTO @ann_memory_hits FROM
 (SELECT id FROM ann_memory FORCE INDEX(vi) WHERE MOD(id,100)=0
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
SELECT COALESCE(SUM(COUNT_ALLOC),0),
       COALESCE(SUM(SUM_NUMBER_OF_BYTES_ALLOC),0)
INTO @ann_memory_empty_alloc_after,@ann_memory_empty_bytes_after
FROM performance_schema.memory_summary_by_thread_by_event_name
WHERE THREAD_ID=@ann_memory_thread AND EVENT_NAME=@ann_memory_event;
SET @ann_memory_empty_alloc_delta=@ann_memory_empty_alloc_after-@ann_memory_empty_alloc_before,
    @ann_memory_empty_bytes_delta=@ann_memory_empty_bytes_after-@ann_memory_empty_bytes_before;
--let $assert_text=The old empty snapshot returns no ANN rows
let $assert_cond= [SELECT @ann_memory_hits] = 0;
--source include/assert.inc
COMMIT;
SET SESSION transaction_isolation=@ann_memory_saved_isolation;

# A fresh snapshot sees the same committed rows through the same selective ANN
# query. Its allocator delta must match the zero-visible-candidate lifecycle.
SELECT COALESCE(SUM(COUNT_ALLOC),0),
       COALESCE(SUM(SUM_NUMBER_OF_BYTES_ALLOC),0),
       COALESCE(SUM(CURRENT_NUMBER_OF_BYTES_USED),0),
       COALESCE(SUM(COUNT_ALLOC-COUNT_FREE),0)
INTO @ann_memory_visible_alloc_before,@ann_memory_visible_bytes_before,
     @ann_memory_base_current,@ann_memory_base_outstanding
FROM performance_schema.memory_summary_by_thread_by_event_name
WHERE THREAD_ID=@ann_memory_thread AND EVENT_NAME=@ann_memory_event;
SELECT COUNT(*) INTO @ann_memory_hits FROM
 (SELECT id FROM ann_memory FORCE INDEX(vi) WHERE MOD(id,100)=0
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
SELECT COALESCE(SUM(COUNT_ALLOC),0),
       COALESCE(SUM(SUM_NUMBER_OF_BYTES_ALLOC),0),
       COALESCE(SUM(CURRENT_NUMBER_OF_BYTES_USED),0),
       COALESCE(SUM(COUNT_ALLOC-COUNT_FREE),0)
INTO @ann_memory_visible_alloc_after,@ann_memory_visible_bytes_after,
     @ann_memory_after_current,@ann_memory_after_outstanding
FROM performance_schema.memory_summary_by_thread_by_event_name
WHERE THREAD_ID=@ann_memory_thread AND EVENT_NAME=@ann_memory_event;
SET @ann_memory_visible_alloc_delta=@ann_memory_visible_alloc_after-@ann_memory_visible_alloc_before,
    @ann_memory_visible_bytes_delta=@ann_memory_visible_bytes_after-@ann_memory_visible_bytes_before;
--let $assert_text=All ten filtered snapshot survivors are returned
let $assert_cond= [SELECT @ann_memory_hits] = 10;
--source include/assert.inc
--let $assert_text=Committed snapshot candidates allocate no own-key storage beyond empty-set scan overhead
let $assert_cond=
  [SELECT @ann_memory_visible_alloc_delta] = [SELECT @ann_memory_empty_alloc_delta] AND
  [SELECT @ann_memory_visible_bytes_delta] = [SELECT @ann_memory_empty_bytes_delta] AND
  [SELECT @ann_memory_after_current] = [SELECT @ann_memory_base_current] AND
  [SELECT @ann_memory_after_outstanding] = [SELECT @ann_memory_base_outstanding];
--source include/assert.inc

# Capture the live empty-container baseline for the post-scan release check.
SELECT COALESCE(SUM(CURRENT_NUMBER_OF_BYTES_USED),0),
       COALESCE(SUM(COUNT_ALLOC-COUNT_FREE),0)
INTO @ann_memory_base_current,@ann_memory_base_outstanding
FROM performance_schema.memory_summary_by_thread_by_event_name
WHERE THREAD_ID=@ann_memory_thread AND EVENT_NAME=@ann_memory_event;

# The update does not change vector postings, but makes the visible base rows
# ours. This also checks that DB_TRX_ID comes from the base row, not the posting.
START TRANSACTION;
UPDATE ann_memory SET touched=1;
SET vector_search_max_neighbors=10;
SELECT COUNT(*) INTO @ann_memory_hits FROM
 (SELECT id FROM ann_memory FORCE INDEX(vi) WHERE touched=0
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 1000 ROWS ONLY) hits;
--let $assert_text=Rejected own-written candidates still count toward the memory bound
let $assert_cond= [SELECT @ann_memory_hits] = 0;
--source include/assert.inc
SELECT COUNT(*) INTO @ann_memory_hits FROM
 (SELECT id FROM ann_memory FORCE INDEX(vi)
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 1000 ROWS ONLY) hits;
--let $assert_text=The own-key bound applies even when SQL LIMIT and undo count are larger
let $assert_cond= [SELECT @ann_memory_hits] = 10;
--source include/assert.inc
# Ten long keys are accounted along with their nodes/buckets. The peak must
# include at least ten long keys above the empty-container baseline.
# The upper bound excludes retaining all 1000 keys, on every allocator.
SELECT COALESCE(SUM(CURRENT_NUMBER_OF_BYTES_USED),0),
       COALESCE(SUM(COUNT_ALLOC-COUNT_FREE),0),
       COALESCE(MAX(HIGH_NUMBER_OF_BYTES_USED),0)
INTO @ann_memory_after_current,@ann_memory_after_outstanding,
     @ann_memory_high_bytes
FROM performance_schema.memory_summary_by_thread_by_event_name
WHERE THREAD_ID=@ann_memory_thread AND EVENT_NAME=@ann_memory_event;
--let $assert_text=PK bytes and container storage are instrumented, bounded, and released
let $assert_cond=
  [SELECT @ann_memory_after_current] = [SELECT @ann_memory_base_current] AND
  [SELECT @ann_memory_after_outstanding] = [SELECT @ann_memory_base_outstanding] AND
  [SELECT @ann_memory_high_bytes] >= [SELECT @ann_memory_base_current] + 5120 AND
  [SELECT @ann_memory_high_bytes] < 65536;
--source include/assert.inc
ROLLBACK;
--connection default
--disconnect ann_memory_writer

# Exercise saturation across groups: the first two groups contain ten own-
# written rows each. The last group contains only committed snapshot rows.
# Each of the first groups fits H=10, so admission saturation must not prevent
# the engine from reaching the snapshot group. A one-list fixture could not
# test this distinction: its collector would discard everything after H.
DROP INDEX vi ON ann_memory;
DELETE FROM ann_memory;
INSERT INTO ann_memory(id,pk,v) VALUES
 (1,REPEAT('a',512),TO_VECTOR('[0,0,0]')),
 (335,REPEAT('b',512),TO_VECTOR('[100,0,0]')),
 (668,REPEAT('c',512),TO_VECTOR('[200,0,0]'));
INSERT INTO ann_memory(id,pk,v) WITH RECURSIVE n(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<1000)
 SELECT i,REPEAT(CHAR(65+MOD(i,26)),512),
 TO_VECTOR(CONCAT('[',i/5,',0,0]'))
 FROM n WHERE i NOT IN (1,335,668);
 CREATE VECTOR INDEX vi ON ann_memory(v) USING IVF_AUX_TABLE(distance=EUCLIDEAN,lists=3,encoding=sq8);
UPDATE ann_memory SET v=TO_VECTOR(CONCAT('[',
 IF(id<=10,0,IF(id BETWEEN 335 AND 344,100,200)),',0,0]'));
START TRANSACTION;
UPDATE ann_memory SET touched=1 WHERE id<=10 OR id BETWEEN 335 AND 344;
SELECT COUNT(*),COUNT(DISTINCT id),SUM(touched=1) INTO @ann_memory_hits,@unique_hits,@own_hits FROM
 (SELECT id,touched FROM ann_memory FORCE INDEX(vi)
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 1000 ROWS ONLY) hits;
--let $assert_text=Ten own-written and ten snapshot candidates survive across groups
let $assert_cond=
  [SELECT @ann_memory_hits] = 20 AND
  [SELECT @unique_hits] = 20 AND
  [SELECT @own_hits] = 10;
--source include/assert.inc
SELECT COUNT(*) INTO @ann_memory_hits FROM
 (SELECT id FROM ann_memory FORCE INDEX(vi) WHERE touched=0
  ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 1000 ROWS ONLY) hits;
--let $assert_text=Snapshot rows pass after SQL-rejected own rows saturate admission
let $assert_cond= [SELECT @ann_memory_hits] = 10;
--source include/assert.inc
ROLLBACK;
SET vector_search_max_neighbors=1000;
DROP TABLE ann_memory;
UPDATE performance_schema.setup_instruments SET ENABLED=@ann_memory_enabled
 WHERE NAME=@ann_memory_event;
--echo # ANN own-key memory is accounted, bounded and released
