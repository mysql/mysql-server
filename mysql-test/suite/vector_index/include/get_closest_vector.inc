# Copyright 2026 Google LLC

# Both use the public distance function. Hints distinguish exhaustive reference
# search from ANN: an unhinted finite ORDER BY DISTANCE can itself select ANN.
--let $knn=`SELECT id, vector_to_string(emb) FROM t1 IGNORE INDEX(vec_index) WHERE emb IS NOT NULL ORDER BY vector_distance(emb, string_to_vector('$target_vector'), 'EUCLIDEAN') FETCH APPROXIMATE FIRST 1 ROWS ONLY`
--let $ann=`SELECT id, vector_to_string(emb) FROM t1 FORCE INDEX(vec_index) WHERE emb IS NOT NULL ORDER BY vector_distance(emb, string_to_vector('$target_vector'), 'EUCLIDEAN') FETCH APPROXIMATE FIRST 1 ROWS ONLY`
--echo Closest KNN Vector: $knn
--echo Closest ANN Vector: $ann
# Preserve the original SQL NULL-first ordering observation as well as the
# non-NULL nearest-neighbour reference above. This detects NULL/PK rollback loss.
--let $sql_first=`SELECT id, vector_to_string(emb) FROM t1 IGNORE INDEX(vec_index) ORDER BY vector_distance(emb, string_to_vector('$target_vector'), 'EUCLIDEAN') FETCH APPROXIMATE FIRST 1 ROWS ONLY`
--echo First SQL Vector (NULL-first): $sql_first
