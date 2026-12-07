# Shared fixture, not a shared transaction: each test starts from fresh data.
--source include/have_innodb_16k.inc
--source suite/vector_index/include/have_ivf_aux_table.inc
SET SESSION cte_max_recursion_depth=2100;
CREATE TABLE ann_cross_list(id INT PRIMARY KEY,v VECTOR(3) NOT NULL) ENGINE=InnoDB;
INSERT INTO ann_cross_list WITH RECURSIVE n(i) AS
  (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<2048)
  SELECT i,TO_VECTOR(CONCAT('[',IF(MOD(i,2)=0,-1,1)*(1000+i),',0,0]')) FROM n;
UPDATE ann_cross_list SET v=TO_VECTOR('[-1000,0,0]') WHERE id=12;
eval CREATE VECTOR INDEX vi ON ann_cross_list(v)
  USING $ann_algorithm(distance=EUCLIDEAN,lists=2,encoding=SQ8);
--connect(reader,localhost,root,,test)
SET SESSION transaction_isolation='REPEATABLE-READ';
SET vector_search_probes=2,
    vector_search_parallel=OFF,vector_search_max_expansion_postings=0;
SET @q=TO_VECTOR('[0,0,0]');
START TRANSACTION WITH CONSISTENT SNAPSHOT;
SELECT COUNT(*) INTO @base_count FROM ann_cross_list;
EXPLAIN FORMAT=JSON INTO @plan
  SELECT COUNT(*),COUNT(DISTINCT id),SUM(id=12) FROM
    (SELECT id FROM ann_cross_list FORCE INDEX(vi)
     ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 50 ROWS ONLY) hits;
--let $assert_text=The aggregate regression query must execute ANN
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
--echo # Snapshot before the foreign update
SELECT COUNT(*) AS returned_rows,COUNT(DISTINCT id) AS unique_pks,
       SUM(id=12) AS old_pk_copies FROM
  (SELECT id FROM ann_cross_list FORCE INDEX(vi)
   ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 50 ROWS ONLY) hits;
--connect(writer,localhost,root,,test)
# Autocommit moves the posting from the negative to the positive list.
UPDATE ann_cross_list SET v=TO_VECTOR('[1000,0,0]') WHERE id=12;
--connection reader
--echo # The foreign update alone leaves the snapshot unchanged
SELECT COUNT(*) AS returned_rows,COUNT(DISTINCT id) AS unique_pks,
       SUM(id=12) AS old_pk_copies FROM
  (SELECT id FROM ann_cross_list FORCE INDEX(vi)
   ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 50 ROWS ONLY) hits;
