--source include/have_innodb_16k.inc
--source include/have_debug.inc
--source suite/vector_index/include/have_ivf_aux_table.inc
SET SESSION cte_max_recursion_depth=2100;
# The predicate keeps only one row in ten. Give the ANN collector enough
# candidates to obtain ten survivors; the default non-iterative heap holds
# only LIMIT candidates before this predicate is evaluated.
SET SESSION vector_search_probes=1,
            vector_search_max_expansion_postings=1000000,
            vector_search_max_neighbors=500, vector_search_parallel=OFF;
SET @q=TO_VECTOR('[0,0,0]');
SET @saved_debug=@@session.debug;

# c65 and g lie beyond the first bitmap word, with holes before them in the
# requested SQL projection. g also exercises Server generated-column handling
# after InnoDB has restored the logical vector index selection.
CREATE TABLE t_ann_template(id INT PRIMARY KEY,v VECTOR(3) NOT NULL
, c0 INT NOT NULL DEFAULT 0
, c1 INT NOT NULL DEFAULT 1
, c2 INT NOT NULL DEFAULT 2
, c3 INT NOT NULL DEFAULT 3
, c4 INT NOT NULL DEFAULT 4
, c5 INT NOT NULL DEFAULT 5
, c6 INT NOT NULL DEFAULT 6
, c7 INT NOT NULL DEFAULT 7
, c8 INT NOT NULL DEFAULT 8
, c9 INT NOT NULL DEFAULT 9
, c10 INT NOT NULL DEFAULT 10
, c11 INT NOT NULL DEFAULT 11
, c12 INT NOT NULL DEFAULT 12
, c13 INT NOT NULL DEFAULT 13
, c14 INT NOT NULL DEFAULT 14
, c15 INT NOT NULL DEFAULT 15
, c16 INT NOT NULL DEFAULT 16
, c17 INT NOT NULL DEFAULT 17
, c18 INT NOT NULL DEFAULT 18
, c19 INT NOT NULL DEFAULT 19
, c20 INT NOT NULL DEFAULT 20
, c21 INT NOT NULL DEFAULT 21
, c22 INT NOT NULL DEFAULT 22
, c23 INT NOT NULL DEFAULT 23
, c24 INT NOT NULL DEFAULT 24
, c25 INT NOT NULL DEFAULT 25
, c26 INT NOT NULL DEFAULT 26
, c27 INT NOT NULL DEFAULT 27
, c28 INT NOT NULL DEFAULT 28
, c29 INT NOT NULL DEFAULT 29
, c30 INT NOT NULL DEFAULT 30
, c31 INT NOT NULL DEFAULT 31
, c32 INT NOT NULL DEFAULT 32
, c33 INT NOT NULL DEFAULT 33
, c34 INT NOT NULL DEFAULT 34
, c35 INT NOT NULL DEFAULT 35
, c36 INT NOT NULL DEFAULT 36
, c37 INT NOT NULL DEFAULT 37
, c38 INT NOT NULL DEFAULT 38
, c39 INT NOT NULL DEFAULT 39
, c40 INT NOT NULL DEFAULT 40
, c41 INT NOT NULL DEFAULT 41
, c42 INT NOT NULL DEFAULT 42
, c43 INT NOT NULL DEFAULT 43
, c44 INT NOT NULL DEFAULT 44
, c45 INT NOT NULL DEFAULT 45
, c46 INT NOT NULL DEFAULT 46
, c47 INT NOT NULL DEFAULT 47
, c48 INT NOT NULL DEFAULT 48
, c49 INT NOT NULL DEFAULT 49
, c50 INT NOT NULL DEFAULT 50
, c51 INT NOT NULL DEFAULT 51
, c52 INT NOT NULL DEFAULT 52
, c53 INT NOT NULL DEFAULT 53
, c54 INT NOT NULL DEFAULT 54
, c55 INT NOT NULL DEFAULT 55
, c56 INT NOT NULL DEFAULT 56
, c57 INT NOT NULL DEFAULT 57
, c58 INT NOT NULL DEFAULT 58
, c59 INT NOT NULL DEFAULT 59
, c60 INT NOT NULL DEFAULT 60
, c61 INT NOT NULL DEFAULT 61
, c62 INT NOT NULL DEFAULT 62
, c63 INT NOT NULL DEFAULT 63
, c64 INT NOT NULL DEFAULT 64
, c65 INT NOT NULL DEFAULT 65
, g INT AS (id+c65) VIRTUAL) ENGINE=InnoDB;
INSERT INTO t_ann_template(id,v)
  WITH RECURSIVE seq(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM seq WHERE i<2048)
  SELECT i,TO_VECTOR(CONCAT('[',i,',0,0]')) FROM seq;
--eval CREATE VECTOR INDEX vi ON t_ann_template(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=1,encoding=sq8)

# The first PK lookup may build its template. A subsequent candidate must not
# rebuild it while its readiness flag is still valid. Both backend producers
# must satisfy this without changing MVCC or result admission.
SET SESSION debug='+d,vector_assert_no_redundant_template_build';
EXPLAIN FORMAT=JSON INTO @plan
  SELECT id,c65,g FROM t_ann_template FORCE INDEX(vi)
  WHERE MOD(id,10)=0 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY;
--let $assert_text=Template reuse regression must execute an ANN distance scan
--let $vector_assert_value= `SELECT JSON_SEARCH(@plan,'one','index_distance_scan') IS NOT NULL`
--let $assert_cond= $vector_assert_value = 1
--source include/assert.inc
SELECT COUNT(*),COALESCE(SUM(c65<>65 OR g<>id+65),0) INTO @n,@bad
FROM (SELECT id,c65,g FROM t_ann_template FORCE INDEX(vi)
      WHERE MOD(id,10)=0 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) candidates;
--let $assert_text=Sparse ANN projection returns ten correct visible rows
--let $assert_cond= [SELECT @n=10 AND @bad=0] = 1
--source include/assert.inc

# Change the projection between executions, then exercise prepared execution
# with different parameters. Read sets and the scan-local template must reset.
SELECT COUNT(*) INTO @n
FROM (SELECT id FROM t_ann_template FORCE INDEX(vi)
      WHERE MOD(id,10)=0 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) candidates;
--let $assert_text=Narrow ANN projection remains complete after a wide projection
--let $assert_cond= [SELECT @n=10] = 1
--source include/assert.inc
PREPARE template_stmt FROM
 'SELECT COUNT(*),COALESCE(SUM(c65<>65 OR g<>id+65),0) INTO @n,@bad
  FROM (SELECT id,c65,g FROM t_ann_template FORCE INDEX(vi)
        WHERE id>? AND MOD(id,10)=0
        ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY) candidates';
SET @lower=0;
EXECUTE template_stmt USING @lower;
--let $assert_text=First prepared ANN execution has the right projection
--let $assert_cond= [SELECT @n=10 AND @bad=0] = 1
--source include/assert.inc
SET @lower=100;
EXECUTE template_stmt USING @lower;
--let $assert_text=Reexecuted ANN scan has the right projection
--let $assert_cond= [SELECT @n=10 AND @bad=0] = 1
--source include/assert.inc
DEALLOCATE PREPARE template_stmt;

# Ordinary access after ANN must not inherit a stale vector lookup template.
SELECT COUNT(*),SUM(c65<>65 OR g<>id+65) INTO @n,@bad
FROM t_ann_template FORCE INDEX(PRIMARY) WHERE id BETWEEN 1 AND 10;
--let $assert_text=Ordinary clustered access after ANN returns the right fields
--let $assert_cond= [SELECT @n=10 AND @bad=0] = 1
--source include/assert.inc
SET SESSION debug=@saved_debug;
DROP TABLE t_ann_template;
--echo ANN template reuse checks passed
