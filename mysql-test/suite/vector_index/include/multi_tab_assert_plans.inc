EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM multi_tab FORCE INDEX(tab_v_l2) WHERE v IS NOT NULL
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[1,2]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
--let $assert_text= tab_v_l2 uses ANN rather than an exact-search fallback
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM multi_tab FORCE INDEX(tab_v_cos) WHERE v IS NOT NULL
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[1,2]'),COSINE) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
--let $assert_text= tab_v_cos uses ANN rather than an exact-search fallback
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM multi_tab FORCE INDEX(tab_w_l2) WHERE w IS NOT NULL
 ORDER BY VECTOR_DISTANCE(w,TO_VECTOR('[1,2,3,4,5]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
--let $assert_text= tab_w_l2 uses ANN rather than an exact-search fallback
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
EXPLAIN FORMAT=JSON INTO @plan SELECT id FROM multi_tab FORCE INDEX(tab_v_l2_alt) WHERE v IS NOT NULL
 ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[1,2]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
--let $assert_text= tab_v_l2_alt uses ANN rather than an exact-search fallback
--let $assert_cond= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--source include/assert.inc
