# Exact multiset oracle: all lists, sufficient posting/candidate budget, no recall assumption.
# group_concat_max_len must exceed the entire sorted PK list on every connection.
delimiter |;
CREATE PROCEDURE check_multi_tab()
BEGIN
  # This oracle compares every fixture row; LIMIT cannot override the heap cap.
  SET SESSION vector_search_max_neighbors=5000;
  SELECT COALESCE(MAX(queries),0) INTO @before_queries FROM information_schema.innodb_vector_indexes
    WHERE table_name='test.multi_tab' AND index_name='tab_v_l2';
  SELECT COUNT(*),GROUP_CONCAT(id ORDER BY id) INTO @got_n,@got_ids
  FROM (SELECT id FROM multi_tab FORCE INDEX(tab_v_l2) WHERE v IS NOT NULL
    ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[1,2]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 5000 ROWS ONLY) candidates;
  SELECT COUNT(*),GROUP_CONCAT(id ORDER BY id) INTO @expected_n,@expected_ids
    FROM multi_tab FORCE INDEX(PRIMARY) WHERE v IS NOT NULL;
  IF @got_n<>@expected_n OR NOT (@got_ids <=> @expected_ids) THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='tab_v_l2 visible PK multiset mismatch';
  END IF;
  SELECT COALESCE(MAX(queries),0) INTO @after_queries FROM information_schema.innodb_vector_indexes
    WHERE table_name='test.multi_tab' AND index_name='tab_v_l2';
  IF @after_queries<=@before_queries THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='tab_v_l2 oracle bypassed ANN';
  END IF;
  SELECT COALESCE(MAX(queries),0) INTO @before_queries FROM information_schema.innodb_vector_indexes
    WHERE table_name='test.multi_tab' AND index_name='tab_v_cos';
  SELECT COUNT(*),GROUP_CONCAT(id ORDER BY id) INTO @got_n,@got_ids
  FROM (SELECT id FROM multi_tab FORCE INDEX(tab_v_cos) WHERE v IS NOT NULL
    ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[1,2]'),COSINE) FETCH APPROXIMATE FIRST 5000 ROWS ONLY) candidates;
  SELECT COUNT(*),GROUP_CONCAT(id ORDER BY id) INTO @expected_n,@expected_ids
    FROM multi_tab FORCE INDEX(PRIMARY) WHERE v IS NOT NULL;
  IF @got_n<>@expected_n OR NOT (@got_ids <=> @expected_ids) THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='tab_v_cos visible PK multiset mismatch';
  END IF;
  SELECT COALESCE(MAX(queries),0) INTO @after_queries FROM information_schema.innodb_vector_indexes
    WHERE table_name='test.multi_tab' AND index_name='tab_v_cos';
  IF @after_queries<=@before_queries THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='tab_v_cos oracle bypassed ANN';
  END IF;
  SELECT COALESCE(MAX(queries),0) INTO @before_queries FROM information_schema.innodb_vector_indexes
    WHERE table_name='test.multi_tab' AND index_name='tab_w_l2';
  SELECT COUNT(*),GROUP_CONCAT(id ORDER BY id) INTO @got_n,@got_ids
  FROM (SELECT id FROM multi_tab FORCE INDEX(tab_w_l2) WHERE w IS NOT NULL
    ORDER BY VECTOR_DISTANCE(w,TO_VECTOR('[1,2,3,4,5]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 5000 ROWS ONLY) candidates;
  SELECT COUNT(*),GROUP_CONCAT(id ORDER BY id) INTO @expected_n,@expected_ids
    FROM multi_tab FORCE INDEX(PRIMARY) WHERE w IS NOT NULL;
  IF @got_n<>@expected_n OR NOT (@got_ids <=> @expected_ids) THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='tab_w_l2 visible PK multiset mismatch';
  END IF;
  SELECT COALESCE(MAX(queries),0) INTO @after_queries FROM information_schema.innodb_vector_indexes
    WHERE table_name='test.multi_tab' AND index_name='tab_w_l2';
  IF @after_queries<=@before_queries THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='tab_w_l2 oracle bypassed ANN';
  END IF;
  SELECT COALESCE(MAX(queries),0) INTO @before_queries FROM information_schema.innodb_vector_indexes
    WHERE table_name='test.multi_tab' AND index_name='tab_v_l2_alt';
  SELECT COUNT(*),GROUP_CONCAT(id ORDER BY id) INTO @got_n,@got_ids
  FROM (SELECT id FROM multi_tab FORCE INDEX(tab_v_l2_alt) WHERE v IS NOT NULL
    ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[1,2]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 5000 ROWS ONLY) candidates;
  SELECT COUNT(*),GROUP_CONCAT(id ORDER BY id) INTO @expected_n,@expected_ids
    FROM multi_tab FORCE INDEX(PRIMARY) WHERE v IS NOT NULL;
  IF @got_n<>@expected_n OR NOT (@got_ids <=> @expected_ids) THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='tab_v_l2_alt visible PK multiset mismatch';
  END IF;
  SELECT COALESCE(MAX(queries),0) INTO @after_queries FROM information_schema.innodb_vector_indexes
    WHERE table_name='test.multi_tab' AND index_name='tab_v_l2_alt';
  IF @after_queries<=@before_queries THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='tab_v_l2_alt oracle bypassed ANN';
  END IF;
END|
delimiter ;|
