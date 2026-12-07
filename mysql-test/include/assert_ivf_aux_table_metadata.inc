# Check optional metadata before normalizing it in generic listing tests.
# The backend control is independent of the information-schema registrations.
# Leaves $ivf_aux_table_metadata_available for subsequent user-visibility checks.
--let $_ivf_metadata_saved_silent=$include_silent
--let $include_silent=1
--let $ivf_aux_table_metadata_available=`SELECT COUNT(*) FROM performance_schema.global_variables WHERE VARIABLE_NAME='innodb_vector_tab_test_mode'`
--let $assert_text=IVF_AUX_TABLE registers all three metadata plugins exactly when compiled in
--let $assert_cond=`SELECT COUNT(*)=3*$ivf_aux_table_metadata_available FROM information_schema.plugins WHERE PLUGIN_NAME IN ('INNODB_ALL_VECTOR_INDEXES','INNODB_VECTOR_INDEXES','INNODB_VECTOR_INDEXES_MEMORY') AND PLUGIN_STATUS='ACTIVE' AND PLUGIN_TYPE='INFORMATION SCHEMA'`
--source include/assert.inc
--let $assert_text=IVF_AUX_TABLE exposes all three information-schema tables exactly when compiled in
--let $assert_cond=`SELECT COUNT(*)=3*$ivf_aux_table_metadata_available FROM information_schema.tables WHERE TABLE_SCHEMA='information_schema' AND TABLE_NAME IN ('INNODB_ALL_VECTOR_INDEXES','INNODB_VECTOR_INDEXES','INNODB_VECTOR_INDEXES_MEMORY')`
--source include/assert.inc
--let $include_silent=$_ivf_metadata_saved_silent
