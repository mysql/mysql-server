# Google's projection-only, non-leading/wrapped/DESC ordering and grouping
# tests select an ANN subset implicitly through APPROX_DISTANCE. Our ordinary
# VECTOR_DISTANCE keeps its scalar meaning. Express the same useful operations
# with an explicit nearest-neighbor subquery, then apply ordinary SQL
# outside it.
SET @saved_explain=@@explain_json_format_version;
SET explain_json_format_version=2;
SET vector_search_probes=4,vector_search_parallel=OFF,
    vector_search_max_expansion_postings=1000000;
CREATE TABLE ann_composition(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO ann_composition VALUES
 (1,TO_VECTOR('[0,0,0]')),(3,TO_VECTOR('[20,0,0]')),
 (5,TO_VECTOR('[40,0,0]')),(7,TO_VECTOR('[60,0,0]'));
INSERT INTO ann_composition WITH RECURSIVE seq(n) AS
 (SELECT 1001 UNION ALL SELECT n+1 FROM seq WHERE n<2000)
 SELECT n,TO_VECTOR('[0,100,0]') FROM seq;
eval CREATE VECTOR INDEX vi ON ann_composition(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=4,encoding=SQ8);
# Add more values through DML, then give each near vector two keys.
DELETE FROM ann_composition WHERE id=7;
INSERT INTO ann_composition VALUES
 (2,TO_VECTOR('[10,0,0]')),(4,TO_VECTOR('[30,0,0]')),(6,TO_VECTOR('[50,0,0]'));
INSERT INTO ann_composition SELECT id+10,v FROM ann_composition WHERE id<=6;
SET @q=TO_VECTOR('[0,0,0]');
--let $ann_subset=SELECT id,VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d FROM ann_composition FORCE INDEX(vi) ORDER BY d FETCH APPROXIMATE FIRST 10 ROWS ONLY
--let $ann_searches=1

# Projection outside the explicit ANN boundary does not need another ORDER BY.
--let $ann_query=WITH hits AS ($ann_subset) SELECT id,d FROM hits
--let $ann_check_query=SELECT COUNT(*),SUM(id),SUM(d) INTO @rows,@sum,@scores FROM ($ann_query) output_rows
--source suite/innodb_vector/include/ann_optimizer_composition_case.inc
--let $assert_text=The explicit subset contains both keys of the five closest vector values
let $assert_cond=
  [SELECT @rows] = 10 AND
  [SELECT @sum] = 80 AND
  ABS(@scores-200) < 1e-8;
--source include/assert.inc
# The same boundary can be spelled as a derived table instead of a CTE.
--let $ann_query=SELECT id,d FROM ($ann_subset) hits
--let $ann_check_query=SELECT COUNT(*),SUM(id),SUM(d) INTO @rows,@sum,@scores FROM ($ann_query) output_rows
--source suite/innodb_vector/include/ann_optimizer_composition_case.inc
--let $assert_text=Derived-table syntax retains the same explicit nearest subset
let $assert_cond=
  [SELECT @rows] = 10 AND
  [SELECT @sum] = 80 AND
  ABS(@scores-200) < 1e-8;
--source include/assert.inc

# A scalar leading sort key orders only the explicitly selected neighbors.
--let $ann_query=WITH hits AS ($ann_subset) SELECT id,d FROM hits ORDER BY MOD(id,3),d LIMIT 6
--let $ann_check_query=SELECT COUNT(*),GROUP_CONCAT(id ORDER BY id) INTO @rows,@keys FROM ($ann_query) output_rows
--source suite/innodb_vector/include/ann_optimizer_composition_case.inc
--let $assert_text=Non-distance-leading order selects the requested six rows within the ANN subset
let $assert_cond=
  [SELECT @rows] = 6 AND
  "[SELECT @keys]" = "1,3,4,12,13,15";
--source include/assert.inc

# All selected distances round to zero; the outer tie key determines membership.
--let $ann_query=WITH hits AS ($ann_subset) SELECT id,d FROM hits ORDER BY ROUND(d,-2),id DESC LIMIT 6
--let $ann_check_query=SELECT COUNT(*),GROUP_CONCAT(id ORDER BY id) INTO @rows,@keys FROM ($ann_query) output_rows
--source suite/innodb_vector/include/ann_optimizer_composition_case.inc
--let $assert_text=Wrapped distance ordering retains the outer tie-key semantics
let $assert_cond=
  [SELECT @rows] = 6 AND
  "[SELECT @keys]" = "5,11,12,13,14,15";
--source include/assert.inc

# Descending order here means farthest within the explicit nearest subset.
--let $ann_query=WITH hits AS ($ann_subset) SELECT id,d FROM hits ORDER BY d DESC,id LIMIT 6
--let $ann_check_query=SELECT COUNT(*),GROUP_CONCAT(id ORDER BY id) INTO @rows,@keys FROM ($ann_query) output_rows
--source suite/innodb_vector/include/ann_optimizer_composition_case.inc
--let $assert_text=Descending outer sort does not silently change the inner nearest-neighbor request
let $assert_cond=
  [SELECT @rows] = 6 AND
  "[SELECT @keys]" = "3,4,5,13,14,15";
--source include/assert.inc

# Group the subset, not the whole base table. LIMIT ten rows yields five groups.
--let $ann_query=WITH hits AS ($ann_subset) SELECT d,COUNT(*) AS n FROM hits GROUP BY d
--let $ann_check_query=SELECT COUNT(*),SUM(n),MIN(n),MAX(n) INTO @groups,@rows,@smallest,@largest FROM ($ann_query) output_rows
--source suite/innodb_vector/include/ann_optimizer_composition_case.inc
--let $assert_text=Grouping aggregates exactly the ten selected neighbors
let $assert_cond=
  [SELECT @groups] = 5 AND
  [SELECT @rows] = 10 AND
  [SELECT @smallest] = 2 AND
  [SELECT @largest] = 2;
--source include/assert.inc
--let $ann_query=WITH hits AS ($ann_subset) SELECT d,COUNT(*) AS n FROM hits GROUP BY d HAVING d>=20 ORDER BY d DESC LIMIT 10
--let $ann_check_query=SELECT COUNT(*),SUM(n),SUM(d) INTO @groups,@rows,@scores FROM ($ann_query) output_rows
--source suite/innodb_vector/include/ann_optimizer_composition_case.inc
--let $assert_text=HAVING filters groups after the explicit ANN boundary
let $assert_cond=
  [SELECT @groups] = 3 AND
  [SELECT @rows] = 6 AND
  ABS(@scores-90) < 1e-8;
--source include/assert.inc

# Multiple distance expressions across two ANN inputs remain independent.
# Each two-row subset contains a duplicate vector under distinct primary keys.
--let $ann_searches=2
--let $ann_query=WITH a AS (SELECT id,VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d FROM ann_composition FORCE INDEX(vi) ORDER BY d FETCH APPROXIMATE FIRST 2 ROWS ONLY), b AS (SELECT id,VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d FROM ann_composition FORCE INDEX(vi) ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[50,0,0]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 2 ROWS ONLY) SELECT a.id AS aid,b.id AS bid,10*a.d-b.d AS score FROM a CROSS JOIN b
--let $ann_check_query=SELECT COUNT(*),SUM(aid),SUM(bid),SUM(score) INTO @rows,@sum_a,@sum_b,@scores FROM ($ann_query) output_rows
--source suite/innodb_vector/include/ann_optimizer_composition_case.inc
--let $assert_text=Two explicit ANN inputs retain independent membership and scalar distance arithmetic
let $assert_cond=
  [SELECT @rows] = 4 AND
  [SELECT @sum_a] = 24 AND
  [SELECT @sum_b] = 44 AND
  ABS(@scores+200) < 1e-8;
--source include/assert.inc

# Also preserve Google's original two-table case, not only two cursors on one
# index. Build a second independent runtime with the same training rows.
CREATE TABLE ann_composition_other(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO ann_composition_other VALUES
 (1,TO_VECTOR('[0,0,0]')),(3,TO_VECTOR('[20,0,0]')),
 (5,TO_VECTOR('[40,0,0]')),(7,TO_VECTOR('[60,0,0]'));
INSERT INTO ann_composition_other SELECT id,v FROM ann_composition WHERE id>=1001;
eval CREATE VECTOR INDEX vi_other ON ann_composition_other(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=4,encoding=SQ8);
DELETE FROM ann_composition_other WHERE id=7;
INSERT INTO ann_composition_other SELECT id,v FROM ann_composition WHERE id<1001 AND id NOT IN (1,3,5);
--let $ann_query=WITH a AS (SELECT id,VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d FROM ann_composition FORCE INDEX(vi) ORDER BY d FETCH APPROXIMATE FIRST 2 ROWS ONLY), b AS (SELECT id,VECTOR_DISTANCE(v,@q,EUCLIDEAN) AS d FROM ann_composition_other FORCE INDEX(vi_other) ORDER BY VECTOR_DISTANCE(v,TO_VECTOR('[50,0,0]'),EUCLIDEAN) FETCH APPROXIMATE FIRST 2 ROWS ONLY) SELECT a.id AS aid,b.id AS bid,10*a.d-b.d AS score FROM a CROSS JOIN b
--let $ann_check_query=SELECT COUNT(*),SUM(aid),SUM(bid),SUM(score) INTO @rows,@sum_a,@sum_b,@scores FROM ($ann_query) output_rows
--source suite/innodb_vector/include/ann_optimizer_composition_case.inc
--let $assert_text=Two indexed tables retain independent ANN inputs and scalar distance arithmetic
let $assert_cond=
  [SELECT @rows] = 4 AND
  [SELECT @sum_a] = 24 AND
  [SELECT @sum_b] = 44 AND
  ABS(@scores+200) < 1e-8;
--source include/assert.inc
DROP TABLE ann_composition_other;
--let $ann_searches=1

CREATE TABLE ann_composition_aux(seq INT PRIMARY KEY,k INT NOT NULL,KEY(k));
INSERT INTO ann_composition_aux SELECT id,id FROM ann_composition WHERE id<=16 AND id<>3;
INSERT INTO ann_composition_aux VALUES(100,2);
# Preserved-side join: key3 is unmatched, and key2 has two matches.
--let $ann_query=WITH hits AS ($ann_subset) SELECT hits.id,aux.seq FROM hits LEFT JOIN ann_composition_aux aux ON hits.id=aux.k
--let $ann_check_query=SELECT COUNT(*),SUM(seq IS NULL),SUM(id=2) INTO @rows,@missing,@fanout FROM ($ann_query) output_rows
--source suite/innodb_vector/include/ann_optimizer_composition_case.inc
--let $assert_text=Outer join of the ANN subset preserves unmatched rows and legitimate fanout
let $assert_cond=
  [SELECT @rows] = 11 AND
  [SELECT @missing] = 1 AND
  [SELECT @fanout] = 2;
--source include/assert.inc
# Nullable-side join is meaningful when the reduced relation is explicit:
# keys6 and16 exist in the base table but were intentionally excluded by hits.
--let $ann_query=WITH hits AS ($ann_subset) SELECT hits.id,aux.k FROM hits RIGHT JOIN ann_composition_aux aux ON hits.id=aux.k
--let $ann_check_query=SELECT COUNT(*),SUM(id IS NULL),GROUP_CONCAT(IF(id IS NULL,k,NULL) ORDER BY k) INTO @rows,@missing,@keys FROM ($ann_query) output_rows
--source suite/innodb_vector/include/ann_optimizer_composition_case.inc
--let $assert_text=An explicit subset on the nullable side exposes only its intentionally absent matches
let $assert_cond=
  [SELECT @rows] = 12 AND
  [SELECT @missing] = 2 AND
  "[SELECT @keys]" = "6,16";
--source include/assert.inc
SELECT COUNT(*),SUM(base.id IS NULL) INTO @rows,@missing FROM ann_composition base
 RIGHT JOIN ann_composition_aux aux ON base.id=aux.k;
--let $assert_text=Joining the complete base relation has no missing matches
let $assert_cond=
  [SELECT @rows] = 12 AND
  [SELECT @missing] = 0;
--source include/assert.inc

DROP TABLE ann_composition_aux,ann_composition;
SET explain_json_format_version=@saved_explain;
SET vector_search_probes=DEFAULT,vector_search_parallel=DEFAULT,
    vector_search_max_expansion_postings=DEFAULT;
--echo # Explicit ANN subsets compose with projection, sorting, grouping, HAVING and outer joins
