# Backend selection belongs exclusively to USING, not its option list.
--disable_query_log
--disable_result_log
CREATE TABLE ddl_options(id INT PRIMARY KEY,v VECTOR(3) NOT NULL);
# IVF_AUX_TABLE requires at least 1000 rows even with four requested lists.
INSERT INTO ddl_options WITH RECURSIVE seq(n) AS
 (SELECT 1 UNION ALL SELECT n+1 FROM seq WHERE n<1000)
 SELECT n,TO_VECTOR(CONCAT('[',MOD(n,11),',',MOD(n,17),',',MOD(n,31),']'))
 FROM seq;

# Even a matching redundant algorithm is rejected in each DDL entry point.
--error $algorithm_option_error
eval CREATE VECTOR INDEX vi ON ddl_options(v)
  USING $vector_algorithm(lists=4,algorithm=$vector_algorithm);
--error $algorithm_option_error
eval ALTER TABLE ddl_options ADD VECTOR INDEX vi(v)
  USING $vector_algorithm(lists=4,algorithm='$vector_algorithm');
--error $algorithm_option_error
eval CREATE TABLE bad_inline(id INT PRIMARY KEY,v VECTOR(3),
  VECTOR INDEX vi(v) USING $vector_algorithm(lists=4,algorithm=$vector_algorithm));
--let $assert_text=Rejected inline definition leaves no table behind
--let $assert_cond=`SELECT COUNT(*)=0 FROM information_schema.tables WHERE table_schema=DATABASE() AND table_name='bad_inline'`
--source include/assert.inc

# Duplicate handling is shared by all algorithms and SQL entry points.
--error ER_WRONG_USAGE
eval CREATE VECTOR INDEX vi ON ddl_options(v)
  USING $vector_algorithm(lists=4,LISTS=4);
--error ER_WRONG_USAGE
eval ALTER TABLE ddl_options ADD VECTOR INDEX vi(v)
  USING $vector_algorithm(lists=4,distance=EUCLIDEAN,DISTANCE=EUCLIDEAN);
--error ER_WRONG_USAGE
eval CREATE TABLE bad_inline(id INT PRIMARY KEY,v VECTOR(3),
  VECTOR INDEX vi(v) USING $vector_algorithm(lists=4,encoding=sq8,ENCODING=sq8));

# The SQL noun is encoding; the old verb spelling is not an alias.
--error ER_WRONG_USAGE
eval CREATE VECTOR INDEX vi ON ddl_options(v) USING $vector_algorithm(lists=4,encode=sq8);

# The common vocabulary applies before backend semantic validation.
--error ER_WRONG_USAGE
eval CREATE VECTOR INDEX vi ON ddl_options(v) USING $vector_algorithm(lists='4');
--error ER_WRONG_USAGE
eval CREATE VECTOR INDEX vi ON ddl_options(v) USING $vector_algorithm(lists=4,distance=1);
--error ER_WRONG_USAGE
eval CREATE VECTOR INDEX vi ON ddl_options(v) USING $vector_algorithm(lists=4,encoding=1);
--error ER_WRONG_USAGE
eval CREATE VECTOR INDEX vi ON ddl_options(v) USING $vector_algorithm(lists=4,distance=unknown);
--error ER_WRONG_USAGE
eval CREATE VECTOR INDEX vi ON ddl_options(v) USING $vector_algorithm(lists=4,encoding=unknown);
--error ER_WRONG_USAGE
eval CREATE VECTOR INDEX vi ON ddl_options(v) USING $vector_algorithm(lists=4,gipk=blah);
# Both values are recognized by common SQL analysis but unsupported here.
if ($vector_algorithm == IVF_AUX_TABLE)
{
  --error ER_WRONG_USAGE
  CREATE VECTOR INDEX vi ON ddl_options(v) USING IVF_AUX_TABLE(lists=4,encoding=flat);
  # Values above 32 bits must reach backend validation without wrapping to 4.
  --error ER_WRONG_USAGE
  CREATE VECTOR INDEX vi ON ddl_options(v) USING IVF_AUX_TABLE(lists=4294967300);
  --error ER_WRONG_USAGE
  CREATE VECTOR INDEX vi ON ddl_options(v) USING IVF_AUX_TABLE(lists=18446744073709551615);
}

# Non-integer numeric tokens must not be silently converted to integers.
--error ER_PARSE_ERROR
eval CREATE VECTOR INDEX vi ON ddl_options(v) USING $vector_algorithm(lists=4.5);
--error ER_PARSE_ERROR
eval CREATE VECTOR INDEX vi ON ddl_options(v) USING $vector_algorithm(lists=18446744073709551616);

# A normal definition still builds and trains on the seeded rows.
eval CREATE VECTOR INDEX vi ON ddl_options(v) USING $vector_algorithm(LiStS=4,distance='eUcLiDeAn');
--let $assert_text=USING alone still identifies the backend and creates the index
--let $assert_cond=`SELECT COUNT(*)=1 FROM information_schema.statistics WHERE table_schema=DATABASE() AND table_name='ddl_options' AND index_name='vi' AND index_type='VECTOR'`
--source include/assert.inc
DROP TABLE ddl_options;
--enable_result_log
--enable_query_log
--echo Algorithm is selected only by USING.
