# Inspect structure rather than costs, row estimates or generated table names.
# $sort_query is the SELECT subsequently executed by the caller.
# $sort_direct=1 requires ANN without an expression-preservation stage.
# $sort_direct=0 requires preservation; $sort_ann selects ANN versus the
# ordinary-access control. Both optimizers must retain the requested ANN path.
eval EXPLAIN FORMAT=JSON INTO @sort_plan $sort_query;
SET @sort_preserves_values=
  JSON_SEARCH(@sort_plan,'one','stream') IS NOT NULL OR
  JSON_SEARCH(@sort_plan,'one','materialize') IS NOT NULL;
if ($sort_direct)
{
  SELECT JSON_SEARCH(@sort_plan,'one','index_distance_scan') IS NOT NULL
           AS uses_ann,
         NOT @sort_preserves_values AS avoids_expression_materialization;
}
if (!$sort_direct)
{
  eval SELECT @sort_preserves_values AS preserves_expression_values, (JSON_SEARCH(@sort_plan,'one','index_distance_scan') IS NOT NULL) = $sort_ann AS uses_expected_access;
}
