# New connections inherit the optimizer selected by the MTR combination.
# The posting visible to the reader's snapshot predates the writer's change.
# The reader then changes/deletes the current base row itself. The old posting
# must not leak through the shared clustered-row visibility check.
--connect(ann_reader,localhost,root,,test)
SET explain_json_format_version=2;
SET vector_search_probes=1,
    vector_search_parallel=OFF,vector_search_max_expansion_postings=1000000;
SET @q=TO_VECTOR('[0,0,0]');
START TRANSACTION WITH CONSISTENT SNAPSHOT;
--connect(ann_writer,localhost,root,,test)
UPDATE ann_opt SET v=TO_VECTOR('[8,0,0]') WHERE id=1;
--connection ann_reader
UPDATE ann_opt SET id=1001 WHERE id=1;
--let $ann_expected=1
--let $ann_query= SELECT id FROM ann_opt FORCE INDEX(vi) WHERE keep_row=1 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY
--source suite/innodb_vector/include/ann_optimizer_plan.inc
--echo # Own PK update rejects the obsolete snapshot posting
SELECT id FROM ann_opt FORCE INDEX(vi) WHERE keep_row=1
 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY;
ROLLBACK;
--connection ann_writer
UPDATE ann_opt SET v=TO_VECTOR('[1,0,0]') WHERE id=1;
--connection ann_reader
START TRANSACTION WITH CONSISTENT SNAPSHOT;
--connection ann_writer
UPDATE ann_opt SET v=TO_VECTOR('[8,0,0]') WHERE id=1;
--connection ann_reader
DELETE FROM ann_opt WHERE id=1;
--echo # Own DELETE also rejects the obsolete snapshot posting
SELECT id FROM ann_opt FORCE INDEX(vi) WHERE keep_row=1
 ORDER BY VECTOR_DISTANCE(v,@q,EUCLIDEAN) FETCH APPROXIMATE FIRST 3 ROWS ONLY;
ROLLBACK;
--connection ann_writer
UPDATE ann_opt SET v=TO_VECTOR('[1,0,0]') WHERE id=1;
--connection default
--disconnect ann_reader
--disconnect ann_writer
