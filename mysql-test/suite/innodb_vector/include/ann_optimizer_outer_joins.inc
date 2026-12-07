# $ann_debug_checks selects fault injection / forced row-ID sorting.
# Callers enabling it must source have_debug.inc. Separate wrappers
# keep SQL and expected errors visible in results on both build types.
# Google tests ANN on the preserved side of an outer join. Both optimizers
# must support the same SQL shape, without STRAIGHT_JOIN or buffering hints.
SET @saved_explain=@@explain_json_format_version;
SET explain_json_format_version=2;
SET vector_search_probes=1,vector_search_parallel=OFF,
    vector_search_max_expansion_postings=1000000;
CREATE TABLE ao_docs(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
INSERT INTO ao_docs WITH RECURSIVE seq(n) AS
 (SELECT 1 UNION ALL SELECT n+1 FROM seq WHERE n<1000)
 SELECT n,TO_VECTOR(CONCAT('[',IF(n<=10,n,100),',0,0]')) FROM seq;
eval CREATE VECTOR INDEX vi ON ao_docs(v) USING $ann_algorithm(distance=EUCLIDEAN,lists=1,encoding=SQ8);
CREATE TABLE ao_tags(id INT PRIMARY KEY,doc_id INT NOT NULL,
                    label VARCHAR(10) NOT NULL,KEY by_doc(doc_id));
INSERT INTO ao_tags VALUES(21,2,'keep'),(22,2,'keep'),(31,3,'drop'),(9901,2001,'orphan');
ANALYZE TABLE ao_docs,ao_tags;
SET @q=TO_VECTOR('[0,0,0]');

--let $case=0
--let $remaining=5
while ($remaining)
{
  if ($case==0)
  {
    --let $ann_query=SELECT d.id AS did,t.id AS tid FROM ao_docs d FORCE INDEX(vi) LEFT JOIN ao_tags t ON t.doc_id=d.id ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN),t.id FETCH APPROXIMATE FIRST 4 ROWS ONLY
    --let $expected=1:NULL,2:21,2:22,3:31
  }
  if ($case==1)
  {
    # RIGHT JOIN spelling with the vector table on the preserved side.
    --let $ann_query=SELECT d.id AS did,t.id AS tid FROM ao_tags t RIGHT JOIN ao_docs d FORCE INDEX(vi) ON t.doc_id=d.id ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN),t.id FETCH APPROXIMATE FIRST 4 ROWS ONLY
    --let $expected=1:NULL,2:21,2:22,3:31
  }
  if ($case==2)
  {
    # A real match rejected by WHERE does not become a NULL-complemented row.
    # The scan must instead continue to document 4 to fill the survivor LIMIT.
    --let $ann_query=SELECT d.id AS did,t.id AS tid FROM ao_docs d FORCE INDEX(vi) LEFT JOIN ao_tags t ON t.doc_id=d.id WHERE t.label='keep' OR t.id IS NULL ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN),t.id FETCH APPROXIMATE FIRST 4 ROWS ONLY
    --let $expected=1:NULL,2:21,2:22,4:NULL
  }
  if ($case==3)
  {
    # Only documents with no matching inner row survive this anti-join form.
    --let $ann_query=SELECT d.id AS did,t.id AS tid FROM ao_docs d FORCE INDEX(vi) LEFT JOIN ao_tags t ON t.doc_id=d.id WHERE t.id IS NULL ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
    --let $expected=1:NULL,4:NULL,5:NULL
  }
  if ($case==4)
  {
    # Filtering in ON has different semantics from filtering in WHERE:
    # document 2 now has no qualifying match and must be NULL-complemented.
    --let $ann_query=SELECT d.id AS did,t.id AS tid FROM ao_docs d FORCE INDEX(vi) LEFT JOIN ao_tags t ON t.doc_id=d.id AND t.label='drop' ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN),t.id FETCH APPROXIMATE FIRST 3 ROWS ONLY
    --let $expected=1:NULL,2:NULL,3:31
  }
  --let $ann_expected=1
  --source suite/innodb_vector/include/ann_optimizer_plan.inc
  --let $assert_text=ANN must drive a streaming outer or anti join
  --let $vector_assert_value= `SELECT JSON_SEARCH(@plan,'one','nested_loop') IS NOT NULL AND JSON_SEARCH(@plan,'one','hash') IS NULL`
  --let $assert_cond= $vector_assert_value = 1
  --source include/assert.inc
  SET @before=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
  eval SELECT GROUP_CONCAT(CONCAT(did,':',COALESCE(CAST(tid AS CHAR),'NULL')) ORDER BY did,tid) INTO @actual FROM ($ann_query) hits;
  --let $assert_text=Outer-join output must preserve NULL rows, filtering and legitimate fanout
  let $assert_cond= "[SELECT @actual]" = "$expected";
  --source include/assert.inc
  --let $assert_text=The outer-join query actually executed IVF_AUX_TABLE
  SET @after=(SELECT queries FROM information_schema.innodb_vector_indexes WHERE index_name='vi');
  --let $assert_cond= [SELECT @after] > [SELECT @before]
  --source include/assert.inc
  --inc $case
  --dec $remaining
}

START TRANSACTION;
UPDATE ao_docs SET v=TO_VECTOR('[0.5,0,0]') WHERE id=2;
SELECT COUNT(*),COUNT(DISTINCT CONCAT(did,':',COALESCE(CAST(tid AS CHAR),'NULL')))
 INTO @rows,@unique_rows FROM
 (SELECT d.id AS did,t.id AS tid FROM ao_docs d FORCE INDEX(vi)
  LEFT JOIN ao_tags t ON t.doc_id=d.id
  ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN),t.id FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
--let $assert_text=An own-write duplicate proposal must not repeat outer-join fanout
let $assert_cond=
  [SELECT @rows] = 4 AND
  [SELECT @unique_rows] = 4;
--source include/assert.inc
ROLLBACK;

# Sorting by row IDs must also restore the inner table's NULL-complement flag.
if ($ann_debug_checks)
{
  SET @saved_debug=@@debug;
  SET debug='+d,filesort_force_sort_row_ids';
  SELECT GROUP_CONCAT(CONCAT(did,':',COALESCE(CAST(tid AS CHAR),'NULL')) ORDER BY did,tid)
   INTO @actual FROM
   (SELECT d.id AS did,t.id AS tid FROM ao_docs d FORCE INDEX(vi)
    LEFT JOIN ao_tags t ON t.doc_id=d.id
    ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN),t.id FETCH APPROXIMATE FIRST 4 ROWS ONLY) hits;
  SET debug=@saved_debug;
  --let $assert_text=Row-ID sorting preserves unmatched rows and inner payload identities
  let $assert_cond= "[SELECT @actual]" = "1:NULL,2:21,2:22,3:31";
  --source include/assert.inc
}

# ANN on the NULL-complemented side could make real matches disappear before
# the join and manufacture unmatched rows. Preserve ordinary access here.
--let $ann_expected=0
--let $ann_query=SELECT t.id AS tid,d.id AS did FROM ao_tags t LEFT JOIN ao_docs d FORCE INDEX(vi) ON d.id=t.doc_id ORDER BY VECTOR_DISTANCE(d.v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 10 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
eval SELECT COUNT(*),SUM(did IS NULL),SUM(did IS NOT NULL) INTO @rows,@unmatched,@matched FROM ($ann_query) hits;
--let $assert_text=Only the genuinely orphaned tag is unmatched
let $assert_cond=
  [SELECT @rows] = 4 AND
  [SELECT @unmatched] = 1 AND
  [SELECT @matched] = 3;
--source include/assert.inc

DROP TABLE ao_tags,ao_docs;
SET explain_json_format_version=@saved_explain;
SET vector_search_probes=DEFAULT,vector_search_parallel=DEFAULT,
    vector_search_max_expansion_postings=DEFAULT;
--echo # ANN outer joins: preserved rows, filters, fanout, own writes and NULL payload verified
