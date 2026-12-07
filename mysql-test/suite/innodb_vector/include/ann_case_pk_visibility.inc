--source include/have_innodb_16k.inc
--source suite/vector_index/include/have_ivf_aux_table.inc
SET SESSION cte_max_recursion_depth=2100;
CREATE TABLE ann_case_pk(
  id VARCHAR(16) CHARACTER SET utf8mb4 COLLATE utf8mb4_general_ci PRIMARY KEY,
  v VECTOR(3) NOT NULL
) ENGINE=InnoDB;
INSERT INTO ann_case_pk WITH RECURSIVE n(i) AS
  (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<2048)
  SELECT IF(i=12,'a',CONCAT('r',LPAD(i,4,'0'))),
         TO_VECTOR(CONCAT('[',IF(MOD(i,2)=0,-1,1)*(1000+i),',0,0]')) FROM n;
UPDATE ann_case_pk SET v=TO_VECTOR('[-1000,0,0]') WHERE id='a';
eval CREATE VECTOR INDEX vi ON ann_case_pk(v)
  USING $ann_algorithm(distance=EUCLIDEAN,lists=2,encoding=SQ8);
--connect(reader,localhost,root,,test)
SET SESSION transaction_isolation='REPEATABLE-READ';
SET vector_search_probes=2;
SET @q=TO_VECTOR('[0,0,0]');
SET @expected_hex='61',@expected_vector=TO_VECTOR('[-1000,0,0]');
START TRANSACTION WITH CONSISTENT SNAPSHOT;
--echo # Initial snapshot sees lowercase a once
--source suite/innodb_vector/include/ann_case_pk_check.inc
--connect(writer,localhost,root,,test)
UPDATE ann_case_pk SET id='A' WHERE id='a';
--connection reader
--echo # Foreign case-only update: old read view still sees lowercase a once
--source suite/innodb_vector/include/ann_case_pk_check.inc
# Current-read UPDATE sees the committed A and changes it back to a.
UPDATE ann_case_pk SET id='a' WHERE id='a';
--echo # Reader's own case-only update sees lowercase a once
--source suite/innodb_vector/include/ann_case_pk_check.inc
SAVEPOINT before_uppercase;
UPDATE ann_case_pk SET id='A' WHERE id='a';
SET @expected_hex='41';
--echo # Reader changes its own PK to uppercase A
--source suite/innodb_vector/include/ann_case_pk_check.inc
ROLLBACK TO SAVEPOINT before_uppercase;
SET @expected_hex='61';
--echo # Savepoint rollback restores lowercase a
--source suite/innodb_vector/include/ann_case_pk_check.inc
ROLLBACK;
START TRANSACTION WITH CONSISTENT SNAPSHOT;
SET @expected_hex='41';
--echo # A fresh read view sees the committed uppercase A once
--source suite/innodb_vector/include/ann_case_pk_check.inc
COMMIT;

# Repeat with a foreign vector move to leave historical postings in two lists.
--connection writer
UPDATE ann_case_pk SET id='a',v=TO_VECTOR('[-1000,0,0]') WHERE id='a';
--connection reader
START TRANSACTION WITH CONSISTENT SNAPSHOT;
SET @expected_hex='61',@expected_vector=TO_VECTOR('[-1000,0,0]');
--echo # Fresh lowercase snapshot before a cross-list move
--source suite/innodb_vector/include/ann_case_pk_check.inc
--connection writer
UPDATE ann_case_pk SET id='A',v=TO_VECTOR('[1000,0,0]') WHERE id='a';
--connection reader
--echo # Foreign case and list change still returns the old lowercase version
--source suite/innodb_vector/include/ann_case_pk_check.inc
UPDATE ann_case_pk SET id='a',v=TO_VECTOR('[999,0,0]') WHERE id='a';
SET @expected_vector=TO_VECTOR('[999,0,0]');
--echo # Own cross-list update keeps lowercase a unique
--source suite/innodb_vector/include/ann_case_pk_check.inc
SAVEPOINT before_uppercase;
UPDATE ann_case_pk SET id='A',v=TO_VECTOR('[998,0,0]') WHERE id='a';
SET @expected_hex='41',@expected_vector=TO_VECTOR('[998,0,0]');
--echo # Own cross-list uppercase update keeps A unique
--source suite/innodb_vector/include/ann_case_pk_check.inc
ROLLBACK TO SAVEPOINT before_uppercase;
SET @expected_hex='61',@expected_vector=TO_VECTOR('[999,0,0]');
--echo # Cross-list savepoint rollback restores one lowercase version
--source suite/innodb_vector/include/ann_case_pk_check.inc
ROLLBACK;
START TRANSACTION WITH CONSISTENT SNAPSHOT;
SET @expected_hex='41',@expected_vector=TO_VECTOR('[1000,0,0]');
--echo # Fresh snapshot sees one committed uppercase version in the new list
--source suite/innodb_vector/include/ann_case_pk_check.inc
COMMIT;
--disconnect reader
--disconnect writer
--connection default
DROP TABLE ann_case_pk;
