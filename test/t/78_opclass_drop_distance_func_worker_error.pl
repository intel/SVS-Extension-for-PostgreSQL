# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: PostgreSQL

# 78_opclass_drop_distance_func_worker_error.pl -- VamanaGetDistanceMetric's
# "no distance function found for vamana index" error is reachable from the
# background worker, not just dead code behind core's own earlier check on
# the backend path. A fresh backend's REINDEX after dropping support
# function 1 from an opclass's family never reaches it: core's own
# index_getprocinfo rejects the missing support function first (asserted
# below as a control). The worker's own load path has no such earlier
# check in front of it, so it is the one place this error is live.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep);

use FindBin qw($Bin);
use lib "$Bin/../perl";
use VamanaTestUtils qw(:all);

# Poll until the vamana worker pid differs from $old (and is numeric), or
# timeout.  wait_for_worker reports only the current pid, which can still be
# the old, shutting-down worker for a window after a restart is requested;
# that old worker's own shutdown-time checkpoint attempt can log a similarly
# worded error incidentally, racing the one this test means to provoke.
sub wait_for_new_worker_pid
{
	my ($node, $old, $attempts) = @_;
	$attempts //= 60;
	for my $i (1 .. $attempts)
	{
		usleep(500_000);
		my $pid = $node->safe_psql('postgres',
			"SELECT pid FROM pg_stat_activity "
		  . "WHERE backend_type = 'vamana worker' LIMIT 1;");
		chomp $pid;
		return $pid if $pid =~ /^\d+$/ && $pid ne $old;
	}
	return '';
}

my $node = PostgreSQL::Test::Cluster->new('opclass_drop_distance_func');
$node->init;
$node->append_conf('postgresql.conf', "shared_preload_libraries = 'svs'");
$node->append_conf('postgresql.conf', "wal_level = logical");
$node->append_conf('postgresql.conf', "max_replication_slots = 10");
$node->append_conf('postgresql.conf', "max_wal_senders = 10");
$node->start;

$node->safe_psql('postgres', "CREATE EXTENSION vector;");
$node->safe_psql('postgres', "CREATE EXTENSION svs;");
$node->safe_psql('postgres',
	"INSERT INTO vamana_databases (datname, enabled) VALUES ('postgres', true);");

my $initial_pid = wait_for_worker($node);
ok($initial_pid =~ /^\d+$/, 'worker is running');

# FUNCTION 1 is added as a loose family member (not declared directly on
# the opclass), since an opclass's own required support function cannot
# be dropped while that opclass still needs it; a loose member can.
$node->safe_psql('postgres', qq(
	CREATE OPERATOR CLASS drop_distance_func_ops
		FOR TYPE vector USING vamana AS
		OPERATOR 1 <-> (vector, vector) FOR ORDER BY float_ops;

	ALTER OPERATOR FAMILY drop_distance_func_ops USING vamana
		ADD FUNCTION 1 (vector, vector) vector_l2_squared_distance(vector, vector);

	CREATE TABLE drop_distance_func_tbl (id serial PRIMARY KEY, val vector($dim));
	INSERT INTO drop_distance_func_tbl (val)
		SELECT ARRAY[$array_sql]::vector FROM generate_series(1, 50);
	CREATE INDEX drop_distance_func_idx ON drop_distance_func_tbl
		USING vamana (val drop_distance_func_ops);
));

$node->safe_psql('postgres',
	"ALTER OPERATOR FAMILY drop_distance_func_ops USING vamana "
  . "DROP FUNCTION 1 (vector, vector);");

# Control: confirm the drop actually reached the catalog, via a fresh
# connection (a session that already had this index's relcache built from
# before the drop can give a stale answer here; a new connection cannot).
# This still fails, but with core's own generic message, not
# VamanaGetDistanceMetric's: index_getprocinfo rejects the missing support
# function before the AM-specific code is ever reached.
{
	my ($ret, $stdout, $stderr) = $node->psql('postgres',
		"REINDEX INDEX drop_distance_func_idx;");
	isnt($ret, 0, 'a backend REINDEX fails once support function 1 is dropped');
	like($stderr, qr/missing support function 1 for attribute 1 of index/,
		"the backend REINDEX failure is core's own generic check, not ours");
}

# Force a fresh load attempt: svs_restart_worker drops the worker's resident
# cache, so the index is not-yet-loaded again regardless of whether the
# build itself left it resident. wait_for_worker alone is not enough here:
# it reports the first vamana worker row it sees, which can still be the
# old, shutting-down worker. That old worker's own shutdown-time checkpoint
# attempt on the now-unloadable index logs a similarly worded message, which
# would make wait_for_log below pass without ever exercising the warmup
# path this test means to cover. Confirming a genuinely new pid guarantees
# the old worker (and its shutdown sequence) is done before warmup runs.
$node->safe_psql('postgres', "SELECT svs_restart_worker('postgres');");
my $new_pid = wait_for_new_worker_pid($node, $initial_pid);
ok($new_pid =~ /^\d+$/, 'a new worker pid appears after restart');

my $log_offset = -s $node->logfile;

# svs_warmup_index's own SQL-level success/failure is not asserted on here.
# The worker's log is the one place this failure is actually observable.
$node->safe_psql('postgres', "SELECT svs_warmup_index('drop_distance_func_idx');");

$node->wait_for_log(qr/no distance function found for vamana index/, $log_offset);
pass('worker logs the extension\'s own error after support function 1 is dropped');

$node->stop;

done_testing();
