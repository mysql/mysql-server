# Skip tests requiring the auxiliary-table backend when it is not compiled in.
--disable_query_log
if (`SELECT COUNT(*)=0 FROM information_schema.plugins WHERE plugin_name='INNODB_VECTOR_INDEXES'`)
{
  --skip Requires WITH_IVF_AUX_TABLE
}
--enable_query_log
