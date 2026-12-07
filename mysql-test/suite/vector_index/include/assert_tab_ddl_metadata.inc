# Check effective logical options and independently compare them with the model.
# Caller sets $ddl_distance (1=EUCLIDEAN, 2=COSINE, 3=DOT) and $ddl_lists
# (zero means the CREATE request left the count to training).
SELECT GET_DD_PROPERTY_KEY_VALUE(options,'distance') AS distance,
       GET_DD_PROPERTY_KEY_VALUE(options,'encoding') AS encoding,
       GET_DD_PROPERTY_KEY_VALUE(options,'lists') AS lists,
       GET_DD_PROPERTY_KEY_VALUE(options,'distance') IS NOT NULL
         AND GET_DD_PROPERTY_KEY_VALUE(options,'encoding')='SQ8'
         AND GET_DD_PROPERTY_KEY_VALUE(options,'lists')>0 AS logical_options_valid
FROM mysql.indexes WHERE name='t1_j';
--let $assert_text=IVF_AUX_TABLE DD options describe the effective model without private copies
--let $assert_cond= `SELECT COUNT(*)=1 FROM mysql.indexes WHERE name='t1_j' AND type='VECTOR' AND algorithm='IVF_AUX_TABLE' AND options NOT LIKE '%gcp_%' AND options NOT REGEXP '(^|;)metric=' AND GET_DD_PROPERTY_KEY_VALUE(options,'distance')=ELT($ddl_distance,'EUCLIDEAN','COSINE','DOT') AND GET_DD_PROPERTY_KEY_VALUE(options,'encoding')='SQ8' AND GET_DD_PROPERTY_KEY_VALUE(options,'lists')=IF($ddl_lists=0,(SELECT NUM_LEAVES FROM information_schema.innodb_vector_indexes WHERE index_name='t1_j'),$ddl_lists) AND GET_DD_PROPERTY_KEY_VALUE(options,'lists')>0 AND se_private_data NOT REGEXP '(^|;)(vector_index|vector_algorithm|vector_distance|vector_lists|vector_encode)='`
--source include/assert.inc
SELECT name,type FROM information_schema.innodb_indexes WHERE name='t1_j';
--let $assert_text=Logical index uses DICT_VECTOR with a nonunique DD descriptor
--let $assert_cond= `SELECT COUNT(*)=1 FROM information_schema.innodb_indexes WHERE name='t1_j' AND type=1024`
--source include/assert.inc
SELECT index_name,state FROM information_schema.innodb_vector_indexes WHERE index_name='t1_j';
--let $assert_text=Published IVF_AUX_TABLE index is ready
--let $assert_cond= `SELECT COUNT(*)=1 FROM information_schema.innodb_vector_indexes WHERE index_name='t1_j' AND state='INDEX_READY_TO_USE'`
--source include/assert.inc
