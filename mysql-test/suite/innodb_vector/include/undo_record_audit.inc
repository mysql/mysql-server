--source include/have_debug.inc
--disable_query_log
--disable_result_log
CREATE TABLE ua(id INT PRIMARY KEY,v VECTOR(3),u INT,s INT,KEY si(s)) ENGINE=InnoDB;
INSERT INTO ua WITH RECURSIVE n(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<1000)
 SELECT i,IF(i=1000,NULL,STRING_TO_VECTOR(IF(i<=500,'[-100,0,0]','[100,0,0]'))),7,8 FROM n;
INSERT INTO ua VALUES(0,STRING_TO_VECTOR('[-100,0,0]'),7,8);
eval CREATE VECTOR INDEX vi ON ua(v) USING $backend(distance=EUCLIDEAN,lists=2);
SET @before=(SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s))) FROM ua);
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_insert';
INSERT INTO ua VALUES(2000,STRING_TO_VECTOR('[100,0,0]'),7,8);
SET SESSION debug='-d,undo_record_audit,ua_insert';
ROLLBACK;
--let $assert_text=Undo audit insert: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_delete';
DELETE FROM ua WHERE id=1;
SET SESSION debug='-d,undo_record_audit,ua_delete';
ROLLBACK;
--let $assert_text=Undo audit delete: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_same';
UPDATE ua SET v=STRING_TO_VECTOR('[-99,0,0]') WHERE id=1;
SET SESSION debug='-d,undo_record_audit,ua_same';
ROLLBACK;
--let $assert_text=Undo audit same: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_move';
UPDATE ua SET v=STRING_TO_VECTOR('[100,0,0]') WHERE id=1;
SET SESSION debug='-d,undo_record_audit,ua_move';
ROLLBACK;
--let $assert_text=Undo audit move: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_unindexed';
UPDATE ua SET u=u+1 WHERE id=1;
SET SESSION debug='-d,undo_record_audit,ua_unindexed';
ROLLBACK;
--let $assert_text=Undo audit unindexed: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_indexed';
UPDATE ua SET s=s+1 WHERE id=1;
SET SESSION debug='-d,undo_record_audit,ua_indexed';
ROLLBACK;
--let $assert_text=Undo audit indexed: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_pk';
UPDATE ua SET id=2001 WHERE id=1;
SET SESSION debug='-d,undo_record_audit,ua_pk';
ROLLBACK;
--let $assert_text=Undo audit pk: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_to_null';
UPDATE ua SET v=NULL WHERE id=1;
SET SESSION debug='-d,undo_record_audit,ua_to_null';
ROLLBACK;
--let $assert_text=Undo audit to_null: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_from_null';
UPDATE ua SET v=STRING_TO_VECTOR('[100,0,0]') WHERE id=1000;
SET SESSION debug='-d,undo_record_audit,ua_from_null';
ROLLBACK;
--let $assert_text=Undo audit from_null: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_null_delete';
DELETE FROM ua WHERE id=1000;
SET SESSION debug='-d,undo_record_audit,ua_null_delete';
ROLLBACK;
--let $assert_text=Undo audit null_delete: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_reuse';
DELETE FROM ua WHERE id=1;
INSERT INTO ua VALUES(1,STRING_TO_VECTOR('[-99,0,0]'),9,10);
SET SESSION debug='-d,undo_record_audit,ua_reuse';
ROLLBACK;
--let $assert_text=Undo audit reuse: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_noop';
UPDATE ua SET v=v,id=id,u=u WHERE id=1;
SET SESSION debug='-d,undo_record_audit,ua_noop';
ROLLBACK;
--let $assert_text=Undo audit noop: rollback restores the complete base row set
--let $assert_cond= `SELECT SUM(CRC32(CONCAT_WS(':',id,COALESCE(HEX(v),'NULL'),u,s)))=@before FROM ua`
--source include/assert.inc
DROP TABLE ua;
# Case-only PK changes still differ as bytes, even with a case-insensitive PK.
CREATE TABLE ua(id VARCHAR(8) COLLATE utf8mb4_0900_ai_ci PRIMARY KEY,v VECTOR(3),u INT,s INT,KEY si(s));
INSERT INTO ua WITH RECURSIVE n(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<1000)
 SELECT CONCAT('a',i),STRING_TO_VECTOR(IF(i<=500,'[-100,0,0]','[100,0,0]')),7,8 FROM n;
eval CREATE VECTOR INDEX vi ON ua(v) USING $backend(distance=EUCLIDEAN,lists=2);
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_pk_case';
UPDATE ua SET id='A1' WHERE id='a1';
SET SESSION debug='-d,undo_record_audit,ua_pk_case';
ROLLBACK;
--let $assert_text=Case-only PK rollback restores original bytes
--let $assert_cond= `SELECT HEX(id)=HEX('a1') FROM ua WHERE id='a1'`
--source include/assert.inc
DROP TABLE ua;
# Confirm the main vector-update result at the discussed 768 dimensions too.
CREATE TABLE ua(id INT PRIMARY KEY,v VECTOR(768),u INT,s INT,KEY si(s));
SET @neg=REPEAT(CAST(STRING_TO_VECTOR('[-100]') AS BINARY),768);
SET @pos=REPEAT(CAST(STRING_TO_VECTOR('[100]') AS BINARY),768);
INSERT INTO ua WITH RECURSIVE n(i) AS
 (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<1000)
 SELECT i,IF(i<=500,@neg,@pos),7,8 FROM n;
eval CREATE VECTOR INDEX vi ON ua(v) USING $backend(distance=EUCLIDEAN,lists=2);
START TRANSACTION;
SET SESSION debug='+d,undo_record_audit,ua_768';
UPDATE ua SET v=@pos WHERE id=1;
SET SESSION debug='-d,undo_record_audit,ua_768';
ROLLBACK;
--let $assert_text=768D rollback restores original float bytes
--let $assert_cond= `SELECT HEX(v)=HEX(@neg) FROM ua WHERE id=1`
--source include/assert.inc
DROP TABLE ua;
--enable_query_log
--enable_result_log
--echo Undo audit operations and rollback checks passed.
