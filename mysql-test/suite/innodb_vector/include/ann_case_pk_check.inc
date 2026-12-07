# Caller supplies the expected visible PK spelling and vector. Check both
# collation equality and byte equality: either alone can conceal a regression.
--let $case_modes=4
while ($case_modes)
{
  eval SET vector_search_parallel=MOD($case_modes,2),
    vector_search_max_expansion_postings=($case_modes>2);
  EXPLAIN FORMAT=JSON INTO @plan
    SELECT COUNT(*),COUNT(DISTINCT id),COUNT(DISTINCT HEX(id)),SUM(id='a'),
           GROUP_CONCAT(IF(id='a',HEX(id),NULL)),
           GROUP_CONCAT(IF(id='a',HEX(v),NULL)) FROM
      (SELECT id,v FROM ann_case_pk FORCE INDEX(vi)
       ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 50 ROWS ONLY) hits;
  --let $assert_text=Every case-sensitive observation must actually execute ANN
  --let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
  --source include/assert.inc
  SELECT COUNT(*),COUNT(DISTINCT id),COUNT(DISTINCT HEX(id)),SUM(id='a'),
         GROUP_CONCAT(IF(id='a',HEX(id),NULL)),
         GROUP_CONCAT(IF(id='a',HEX(v),NULL))
    INTO @row_count,@ci_count,@byte_count,@target_count,@target_hex,@target_vector
    FROM (SELECT id,v FROM ann_case_pk FORCE INDEX(vi)
          ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 50 ROWS ONLY) hits;
  --let $assert_text=ANN returns one target with the exact visible PK bytes and vector in every search mode
  --let $assert_cond= `SELECT @row_count=50 AND @ci_count=50 AND @byte_count=50 AND @target_count=1 AND @target_hex=@expected_hex AND @target_vector=HEX(@expected_vector)`
  if (!$assert_cond)
  {
    SELECT @@vector_search_parallel,@@vector_search_max_expansion_postings,
           @row_count,@ci_count,@byte_count,@target_count,
           @target_hex,@expected_hex,@target_vector,HEX(@expected_vector);
  }
  --source include/assert.inc
  --dec $case_modes
}
# The ordinary clustered lookup must agree on both spelling and visible value.
SELECT COUNT(*),GROUP_CONCAT(HEX(id)),GROUP_CONCAT(HEX(v))
  INTO @base_count,@base_hex,@base_vector
  FROM ann_case_pk FORCE INDEX(PRIMARY) WHERE id='a';
--let $assert_text=ANN and clustered lookup agree on the visible target version
--let $assert_cond= `SELECT @base_count=1 AND @base_hex=@target_hex AND @base_vector=@target_vector`
--source include/assert.inc
SELECT @row_count AS returned_rows,@ci_count AS collation_distinct,
       @byte_count AS byte_distinct,@target_count AS target_rows,
       @target_hex AS target_hex;
