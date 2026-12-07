# Inputs: $glove_table and $glove_index. The original fixture's id values are
# unique even where the full PK has additional components; verify this premise.
--let $assert_text=GloVe primary-key projection is unique in $glove_table
--let $assert_cond=`SELECT COUNT(*)=COUNT(DISTINCT id) FROM $glove_table`
--source include/assert.inc
--let $shape_label=GloVe distance-first $glove_table
--let $shape_query=SELECT id,gloveword,VECTOR_DISTANCE(embeddings,@search,'EUCLIDEAN') d FROM $glove_table FORCE INDEX($glove_index) WHERE embeddings IS NOT NULL ORDER BY d,id FETCH APPROXIMATE FIRST 10 ROWS ONLY
--let $shape_ann=1
--source suite/vector_index/include/assert_tab_query_shape.inc
SET @before=(SELECT SUM(queries) FROM information_schema.innodb_vector_indexes);
eval SELECT JSON_ARRAYAGG(JSON_OBJECT('id',CAST(id AS CHAR),'distance',d)) INTO @glove_hits FROM (SELECT id,VECTOR_DISTANCE(embeddings,@search,'EUCLIDEAN') d FROM $glove_table FORCE INDEX($glove_index) WHERE embeddings IS NOT NULL ORDER BY d,id FETCH APPROXIMATE FIRST 10 ROWS ONLY) hits;
eval SELECT COUNT(*) AS candidate_count,COUNT(DISTINCT h.pk) AS distinct_key_count,
            COUNT(h.d) AS candidate_scores,
            MAX(ABS(h.d-VECTOR_DISTANCE(b.embeddings,@search,'EUCLIDEAN')))<1e-10 AS original_float_scores_within_tolerance
     FROM JSON_TABLE(@glove_hits,'$[*]' COLUMNS(pk VARCHAR(200) PATH '$.id',d DOUBLE PATH '$.distance')) h
     JOIN $glove_table b IGNORE INDEX($glove_index) ON CAST(b.id AS CHAR)=h.pk;
SELECT COUNT(*) AS candidate_count,COUNT(DISTINCT ordinal) AS candidate_positions,
       SUM(d<prev) AS score_order_violations
FROM (SELECT ordinal,d,LAG(d) OVER(ORDER BY ordinal) prev
      FROM JSON_TABLE(@glove_hits,'$[*]' COLUMNS(ordinal FOR ORDINALITY,d DOUBLE PATH '$.distance')) h) ordered;
--let $assert_text=GloVe captured result executes ANN for $glove_table
--let $assert_cond=`SELECT SUM(queries)>@before FROM information_schema.innodb_vector_indexes`
--source include/assert.inc
--let $assert_text=GloVe ANN returns ten distinct keys for $glove_table
--let $assert_cond=`SELECT COUNT(*)=10 AND COUNT(DISTINCT pk)=10 FROM JSON_TABLE(@glove_hits,'$[*]' COLUMNS(pk VARCHAR(200) PATH '$.id')) h`
--source include/assert.inc
# Compute the reference separately through base rows, with the vector index
# excluded, so the displayed score cannot be a reused quantized scan score.
--let $assert_text=GloVe ANN scores use original floats for $glove_table
--let $assert_cond=`SELECT COUNT(*)=10 AND COUNT(h.d)=10 AND MAX(ABS(h.d-VECTOR_DISTANCE(b.embeddings,@search,'EUCLIDEAN')))<1e-10 FROM JSON_TABLE(@glove_hits,'$[*]' COLUMNS(pk VARCHAR(200) PATH '$.id',d DOUBLE PATH '$.distance')) h JOIN $glove_table b IGNORE INDEX($glove_index) ON CAST(b.id AS CHAR)=h.pk`
--source include/assert.inc
--let $assert_text=GloVe selected candidates are ordered by exact distance for $glove_table
--let $assert_cond=`SELECT COUNT(*)=0 FROM (SELECT d,LAG(d) OVER(ORDER BY ordinal) prev FROM JSON_TABLE(@glove_hits,'$[*]' COLUMNS(ordinal FOR ORDINALITY,d DOUBLE PATH '$.distance')) h) ordered WHERE d<prev`
--source include/assert.inc
--let $check=query_get_value(CHECK TABLE $glove_table,Msg_text,1)
--let $assert_text=GloVe auxiliary index remains consistent for $glove_table
--let $assert_cond= "$check"="OK"
--source include/assert.inc
