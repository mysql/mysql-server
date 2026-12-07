# Fixed 1000-row vector_data.inc fixture, before and after dump/restore.
# Expected IDs were computed independently using float32 inputs and scalar
# double-precision cosine, negative dot product and Euclidean distance.
SET @q=TO_VECTOR('[0.15,0.725,0.6125]');
SET vector_search_probes=8,vector_search_max_neighbors=5000,
    vector_search_max_expansion_postings=0;
SELECT GROUP_CONCAT(i ORDER BY d,i) INTO @rank FROM
 (SELECT i,VECTOR_DISTANCE(j,@q,COSINE) AS d FROM t1 FORCE INDEX(PRIMARY)
  ORDER BY d,i LIMIT 10) top_ten;
--let $assert_text= $ranking_phase exact cosine top ten matches the independent fixture oracle
--let $assert_cond= `SELECT @rank='372,573,994,923,974,436,251,725,376,654'`
--source include/assert.inc
SELECT GROUP_CONCAT(i ORDER BY d,i) INTO @rank FROM
 (SELECT i,VECTOR_DISTANCE(j,@q,DOT) AS d FROM t1 FORCE INDEX(PRIMARY)
  ORDER BY d,i LIMIT 10) top_ten;
--let $assert_text= $ranking_phase exact negative-dot top ten matches the independent fixture oracle
--let $assert_cond= `SELECT @rank='35,628,8,201,284,152,821,798,202,559'`
--source include/assert.inc
SELECT GROUP_CONCAT(i ORDER BY d,i) INTO @rank FROM
 (SELECT i,VECTOR_DISTANCE(j,@q,EUCLIDEAN) AS d FROM t1 FORCE INDEX(PRIMARY)
  ORDER BY d,i LIMIT 10) top_ten;
--let $assert_text= $ranking_phase exact EUCLIDEAN top ten matches the independent fixture oracle
--let $assert_cond= `SELECT @rank='630,725,936,376,157,638,541,965,571,251'`
--source include/assert.inc

# Retain the whole population before selecting the exact top ten. A small SQ8
# collector may legitimately choose different tied candidates after retraining;
# this checks restored-index ranking without promising ordinary ANN exact recall.
EXPLAIN FORMAT=JSON INTO @plan SELECT i,VECTOR_DISTANCE(j,@q,COSINE) AS d
 FROM t1 FORCE INDEX(`tab,)(`) WHERE j IS NOT NULL ORDER BY d,i FETCH APPROXIMATE FIRST 1000 ROWS ONLY;
--let $assert_text= $ranking_phase cosine population ranking uses IVF_AUX_TABLE
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
SELECT GROUP_CONCAT(i ORDER BY d,i) INTO @rank FROM
 (SELECT i,d FROM
   (SELECT i,VECTOR_DISTANCE(j,@q,COSINE) AS d FROM t1 FORCE INDEX(`tab,)(`)
    WHERE j IS NOT NULL ORDER BY d,i FETCH APPROXIMATE FIRST 1000 ROWS ONLY) candidates
  ORDER BY d,i LIMIT 10) top_ten;
--let $assert_text= $ranking_phase full-population IVF_AUX_TABLE ranking matches the exact cosine top ten
--let $assert_cond= `SELECT @rank='372,573,994,923,974,436,251,725,376,654'`
--source include/assert.inc
EXPLAIN FORMAT=JSON INTO @plan SELECT i,VECTOR_DISTANCE(j,@q,EUCLIDEAN) AS d
 FROM t1 FORCE INDEX(second_idx) WHERE j IS NOT NULL ORDER BY d,i FETCH APPROXIMATE FIRST 1000 ROWS ONLY;
--let $assert_text= $ranking_phase EUCLIDEAN population ranking uses the second IVF_AUX_TABLE index
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
SELECT GROUP_CONCAT(i ORDER BY d,i) INTO @rank FROM
 (SELECT i,d FROM
   (SELECT i,VECTOR_DISTANCE(j,@q,'EUCLIDEAN') AS d FROM t1 FORCE INDEX(second_idx)
    WHERE j IS NOT NULL ORDER BY d,i FETCH APPROXIMATE FIRST 1000 ROWS ONLY) candidates
  ORDER BY d,i LIMIT 10) top_ten;
--let $assert_text= $ranking_phase full-population second-index ranking matches the exact EUCLIDEAN top ten
--let $assert_cond= `SELECT @rank='630,725,936,376,157,638,541,965,571,251'`
--source include/assert.inc
