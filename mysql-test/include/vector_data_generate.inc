# Copyright 2026 Google LLC
#
# Generate SQL for a table with an integer primary key and a vector column.
# Required: $vector_data_table, $dimensions, $rows, $deterministic.
# Positive $deterministic generates row k as [k, k+1, ...]; otherwise use
# rand() values. Values use the original generator's %20.7f format.
# Optional: $vector_data_bulk and $vector_data_short_row (default 0).
# The latter makes the second-to-last row one dimension short for error tests.
# Both optional inputs are reset after generation, so they do not leak to
# subsequent calls. All other inputs are left unchanged.
#
# Output: $vector_data_file. Execute it with a separate client, preserving
# the session/transaction behavior of the original generator pipeline:
#   --source include/vector_data_generate.inc
#   --exec $MYSQL test < "$vector_data_file" 2>&1
#   --remove_file $vector_data_file
# Put any expected --error immediately before --exec, not before --source.

--let $vector_data_file= $MYSQLTEST_VARDIR/tmp/vector_data_generate.sql
--let VDG_FILE= $vector_data_file
--let VDG_TABLE= $vector_data_table
--let VDG_DIMENSIONS= $dimensions
--let VDG_ROWS= $rows
--let VDG_DETERMINISTIC= $deterministic
--let VDG_BULK= $vector_data_bulk
--let VDG_SHORT_ROW= $vector_data_short_row

perl;
use strict;
use warnings;

my $table = $ENV{'VDG_TABLE'};
my $dimensions = $ENV{'VDG_DIMENSIONS'};
my $rows = $ENV{'VDG_ROWS'};
my $deterministic = $ENV{'VDG_DETERMINISTIC'};
my $bulk = $ENV{'VDG_BULK'} || 0;
my $short_row = $ENV{'VDG_SHORT_ROW'} || 0;
my $file = $ENV{'VDG_FILE'};
open(my $out, '>', $file) or die "Cannot create $file: $!";
binmode($out) or die "Cannot set binary mode for $file: $!";
print {$out} "CREATE TABLE $table(i INT PRIMARY KEY AUTO_INCREMENT, j VECTOR($dimensions));\n"
  or die "Cannot write $file: $!";
if ($bulk > 0) {
  print {$out} "INSERT INTO $table (i, j) VALUES\n"
    or die "Cannot write $file: $!";
}
for my $k (1 .. $rows) {
  my $count = $dimensions;
  --$count if $short_row > 0 && $k == $rows - 1 && $rows > 1;
  my $values = join(', ', map {
    sprintf('%20.7f', $deterministic > 0 ? $k + $_ : rand())
  } 0 .. $count - 1);
  my $vector = "string_to_vector('[$values]')";
  my $sql = $bulk > 0
    ? "($k, $vector)" . ($k < $rows ? ",\n" : ";\n")
    : "INSERT INTO $table (j) VALUES ($vector);\n";
  print {$out} $sql or die "Cannot write $file: $!";
}
close($out) or die "Cannot close $file: $!";
EOF

--let $vector_data_bulk= 0
--let $vector_data_short_row= 0
