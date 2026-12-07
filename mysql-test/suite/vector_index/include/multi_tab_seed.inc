# The memory-regulator debug hook assumes a single 1000-row sample chunk.
# Other tests retain the larger dataset.
if (!$multi_tab_seed_rows)
{
  --let $multi_tab_seed_rows=2048
}
SET SESSION cte_max_recursion_depth=2100, group_concat_max_len=65535;
SET vector_search_probes=128,
    vector_search_max_expansion_postings=0;
CREATE TABLE multi_tab(id INT PRIMARY KEY, x INT NOT NULL,
  v VECTOR(2), w VECTOR(5), bad VECTOR(2), y INT NOT NULL DEFAULT 0, KEY x_key(x)) ENGINE=InnoDB;
eval INSERT INTO multi_tab
WITH RECURSIVE seq(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM seq WHERE i<$multi_tab_seed_rows)
SELECT i,i,TO_VECTOR(CONCAT('[',1+MOD(i,11),',',1+MOD(i,17),']')),
 TO_VECTOR(CONCAT('[',1+MOD(i,13),',',1+MOD(i,19),',',1+MOD(i,23),',',1+MOD(i,29),',',1+MOD(i,31),']')),NULL,0
FROM seq;
CREATE VECTOR INDEX tab_v_l2 ON multi_tab(v) USING IVF_AUX_TABLE(distance=EUCLIDEAN,lists=4,encoding=sq8);
CREATE VECTOR INDEX tab_v_cos ON multi_tab(v) USING IVF_AUX_TABLE(distance=COSINE,lists=8,encoding=sq8);
CREATE VECTOR INDEX tab_w_l2 ON multi_tab(w) USING IVF_AUX_TABLE(distance=EUCLIDEAN,lists=6,encoding=sq8);
CREATE VECTOR INDEX tab_v_l2_alt ON multi_tab(v) USING IVF_AUX_TABLE(distance=EUCLIDEAN,lists=8,encoding=sq8);
--let $multi_tab_seed_rows=0
