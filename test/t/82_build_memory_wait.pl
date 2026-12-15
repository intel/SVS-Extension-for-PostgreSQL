# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: PostgreSQL

# 82_build_memory_wait.pl -- a build refused only because other builds hold
# svs.max_build_memory waits for them, instead of failing at once.
#
# Database X's CREATE INDEX is parked at vamana-build-governed-pre-confirm,
# after it reserved its build peak, under a ceiling that fits X alone but not
# X plus database Y's build.  Covers:
#   1. Y waits (wait event SvsBuildMemory) and completes once X finishes.
#   2. A cancel during the wait ends it cleanly and leaves no build bytes
#      committed for Y; a retry once X finishes then succeeds.
#   3. statement_timeout ends the wait.
#   4. svs.build_memory_wait_timeout_ms bounds the wait, the refusal comes
#      no sooner than the timeout, and it names both GUCs.
#   5. A build whose own peak exceeds the whole ceiling is refused at once.
#   6. X aborting, not only finishing, releases a waiting Y.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep gettimeofday tv_interval);

use FindBin qw($Bin);
use lib "$Bin/../perl";
use VamanaTestUtils qw(:all);

if (($ENV{enable_injection_points} // 'no') ne 'yes')
{
	plan skip_all => 'server not built with --enable-injection-points';
}

my $confirm_point = 'vamana-build-governed-pre-confirm';

my $node = PostgreSQL::Test::Cluster->new('build_memory_wait');
$node->init;
$node->append_conf('postgresql.conf', "shared_preload_libraries = 'vector,svs'");
$node->append_conf('postgresql.conf', "svs.launcher_database = 'postgres'");
$node->append_conf('postgresql.conf', "wal_level = logical");
$node->append_conf('postgresql.conf', "max_replication_slots = 20");
$node->append_conf('postgresql.conf', "max_wal_senders = 10");
$node->append_conf('postgresql.conf', "svs.max_build_memory = '4096MB'");
$node->append_conf('postgresql.conf', "svs.max_residency_memory = '100000MB'");
$node->append_conf('postgresql.conf', "svs.default_residency_memory = '16000MB'");
$node->append_conf('postgresql.conf', "svs.max_search_work_mem = '800MB'");
$node->append_conf('postgresql.conf', "log_min_messages = 'debug1'");
$node->start;

$node->safe_psql('postgres', "CREATE EXTENSION vector;");
$node->safe_psql('postgres', "CREATE EXTENSION svs;");
$node->safe_psql('postgres', "CREATE EXTENSION injection_points;");
$node->safe_psql('postgres', "CREATE DATABASE wait_x;");
$node->safe_psql('postgres', "CREATE DATABASE wait_y;");
for my $db (qw(wait_x wait_y))
{
	$node->safe_psql($db, "CREATE EXTENSION vector;");
	$node->safe_psql($db, "CREATE EXTENSION svs;");
}
$node->safe_psql('postgres', qq(
	INSERT INTO vamana_databases (datname, enabled)
		VALUES ('wait_x', true), ('wait_y', true);
));
wait_for_worker_db($node, 'wait_x');
wait_for_worker_db($node, 'wait_y');

# Different row counts so X and Y have different build peaks.
$node->safe_psql('wait_x', qq(
	CREATE TABLE x_tbl (id serial PRIMARY KEY, c1 vector($dim));
	INSERT INTO x_tbl (c1) SELECT ARRAY[$array_sql]::vector FROM generate_series(1, 5000) i;
));
$node->safe_psql('wait_y', qq(
	CREATE TABLE y_tbl (id serial PRIMARY KEY, c1 vector($dim));
	INSERT INTO y_tbl (c1) SELECT ARRAY[$array_sql]::vector FROM generate_series(1, 7000) i;
));

my $y_create = 'CREATE INDEX y_idx ON y_tbl USING vamana (c1 vector_l2_ops);';

sub release_x
{
	my ($build_x) = @_;

	$node->safe_psql('postgres', "SELECT injection_points_detach('$confirm_point');");
	$node->safe_psql('postgres', "SELECT injection_points_wakeup('$confirm_point');");
	$build_x->query('SELECT 1');
	unlike($build_x->{stderr}, qr/ERROR/, 'X completes once released')
	  or diag("stderr: $build_x->{stderr}");
	$build_x->quit;
	$node->safe_psql('wait_x', 'DROP INDEX IF EXISTS x_idx;');
}

# Changes svs.max_build_memory and returns once new sessions see it.
sub set_ceiling
{
	my ($value) = @_;

	$node->safe_psql('postgres', "ALTER SYSTEM SET svs.max_build_memory = '$value';");
	$node->reload;
	$node->poll_query_until('postgres',
		"SELECT current_setting('svs.max_build_memory') = '$value';")
	  or die "svs.max_build_memory did not become $value";
}

sub y_index_count
{
	return $node->safe_psql('wait_y',
		"SELECT count(*) FROM pg_indexes WHERE indexname = 'y_idx';");
}

sub y_build_bytes_committed
{
	my ($committed, undef) = worker_committed_totals($node, 'wait_y');
	return $committed;
}

# Starts Y's CREATE INDEX in a background session and returns the session
# and its backend PID once Y is waiting for build memory, or once it has
# stopped running without waiting (so a regression fails here, not on a
# timeout).
sub start_waiting_y
{
	my ($label) = @_;
	my $build_y = $node->background_psql('wait_y', on_error_stop => 0);
	my $y_pid = $build_y->query_safe('SELECT pg_backend_pid();');
	my $waiting = 0;

	chomp $y_pid;
	$build_y->query_until(qr/build_started/, qq(
		\\echo build_started
		$y_create
	));

	for (my $i = 0; $i < 100; $i++)
	{
		my $state = $node->safe_psql('postgres', qq(
			SELECT coalesce(wait_event, '') FROM pg_stat_activity WHERE pid = $y_pid;
		));

		if ($state eq 'SvsBuildMemory')
		{
			$waiting = 1;
			last;
		}
		usleep(100_000);
	}
	ok($waiting, "$label: Y waits for build memory instead of failing");

	return ($build_y, $y_pid);
}

# Park X holding its peak, then lower the ceiling so X still fits but X plus
# Y does not.
my $log_offset = -s $node->logfile;
my $build_x = park_build($node, 'wait_x', 'x_tbl', 'x_idx', $confirm_point);

$node->wait_for_log(qr/buildPeak \(margined\)/, $log_offset);
my ($x_build_peak) = PostgreSQL::Test::Utils::slurp_file($node->logfile, $log_offset)
  =~ /buildPeak \(margined\) (\d+) bytes/;
ok(defined $x_build_peak, 'recovered X\'s buildPeak from its DEBUG1 estimate line');

my $ceiling_mb = int(($x_build_peak + 1024 * 1024 - 1) / (1024 * 1024)) + 1;
set_ceiling("${ceiling_mb}MB");

# 1. Y queues behind X and completes once X releases its peak.
{
	my ($build_y, $y_pid) = start_waiting_y('queue');

	usleep(1_000_000);
	is(y_index_count(), '0', 'queue: Y has not completed while X holds its peak');
	is(y_build_bytes_committed(), '0', 'queue: a waiting Y holds no build bytes');

	release_x($build_x);

	$build_y->query('SELECT 1;');
	unlike($build_y->{stderr}, qr/ERROR/, 'queue: Y completes without error once X finishes')
	  or diag("stderr: $build_y->{stderr}");
	$build_y->quit;
	is(y_index_count(), '1', 'queue: Y\'s index exists');
	$node->safe_psql('wait_y', 'DROP INDEX IF EXISTS y_idx;');
}

# 2. A cancel during the wait ends it and leaks nothing.
{
	$build_x = park_build($node, 'wait_x', 'x_tbl', 'x_idx', $confirm_point);
	my ($build_y, $y_pid) = start_waiting_y('cancel');

	$node->safe_psql('postgres', "SELECT pg_cancel_backend($y_pid);");
	$build_y->query('SELECT 1;');
	like($build_y->{stderr}, qr/canceling statement due to user request/,
		'cancel: the waiting build is cancelled');
	$build_y->quit;
	is(y_index_count(), '0', 'cancel: the cancelled build left no index');
	is(y_build_bytes_committed(), '0', 'cancel: the cancelled build left no build bytes committed');

	release_x($build_x);

	my ($ret) = $node->psql('wait_y', $y_create);
	is($ret, 0, 'cancel: Y\'s retry succeeds once X finishes');
	$node->safe_psql('wait_y', 'DROP INDEX IF EXISTS y_idx;');
}

# 3. statement_timeout ends the wait.
{
	$build_x = park_build($node, 'wait_x', 'x_tbl', 'x_idx', $confirm_point);

	my ($ret, $stdout, $stderr) = $node->psql('wait_y', qq(
		SET statement_timeout = '1s';
		$y_create
	));
	isnt($ret, 0, 'statement_timeout: the waiting build fails');
	like($stderr, qr/canceling statement due to statement timeout/,
		'statement_timeout: the wait ends on statement_timeout')
	  or diag("stderr: $stderr");

	release_x($build_x);
}

# 4. svs.build_memory_wait_timeout_ms bounds the wait.
{
	$build_x = park_build($node, 'wait_x', 'x_tbl', 'x_idx', $confirm_point);

	my $started = [gettimeofday];
	my ($ret, $stdout, $stderr) = $node->psql('wait_y', qq(
		SET svs.build_memory_wait_timeout_ms = 1000;
		$y_create
	));
	my $elapsed = tv_interval($started);
	isnt($ret, 0, 'wait_timeout: the build fails once the wait expires');
	cmp_ok($elapsed, '>=', 0.9,
		'wait_timeout: the refusal comes no sooner than the timeout');
	like($stderr, qr/would exceed svs\.max_build_memory/,
		'wait_timeout: the refusal names svs.max_build_memory')
	  or diag("stderr: $stderr");
	like($stderr, qr/svs\.build_memory_wait_timeout_ms \(1000 ms\)/,
		'wait_timeout: the refusal names svs.build_memory_wait_timeout_ms')
	  or diag("stderr: $stderr");
	is(y_build_bytes_committed(), '0', 'wait_timeout: the refused build left no build bytes committed');

	release_x($build_x);
}

# 5. A peak above the whole ceiling can never fit, so it is refused at once
# even though X holds the pool and the default wait is 60 s.
{
	$build_x = park_build($node, 'wait_x', 'x_tbl', 'x_idx', $confirm_point);
	set_ceiling('1MB');

	my $oversize_offset = -s $node->logfile;
	my $started = [gettimeofday];
	my ($ret, $stdout, $stderr) = $node->psql('wait_y', $y_create);
	my $elapsed = tv_interval($started);

	isnt($ret, 0, 'oversize: the build is refused');
	like($stderr, qr/would exceed svs\.max_build_memory/,
		'oversize: the refusal names svs.max_build_memory')
	  or diag("stderr: $stderr");
	unlike($stderr, qr/svs\.build_memory_wait_timeout_ms/,
		'oversize: the refusal carries no wait hint');
	cmp_ok($elapsed, '<', 5, 'oversize: the refusal does not wait');
	like(PostgreSQL::Test::Utils::slurp_file($node->logfile, $oversize_offset),
		qr/buildPeak \(margined\)/,
		'oversize: the refusal came from the build gate, not the pre-scan');

	set_ceiling("${ceiling_mb}MB");
	release_x($build_x);
}

# 6. X aborting releases a waiting Y.  Last, because cancelling a parked
# injection point leaves its wait slot registered, so a later wakeup of the
# same point would not reach a new waiter.
{
	$build_x = park_build($node, 'wait_x', 'x_tbl', 'x_idx', $confirm_point);
	my $x_pid = $node->safe_psql('postgres', qq(
		SELECT pid FROM pg_stat_activity
		WHERE datname = 'wait_x' AND wait_event = '$confirm_point';
	));
	my ($build_y, $y_pid) = start_waiting_y('abort');

	# Detach first so Y's own build does not park at the same point.
	$node->safe_psql('postgres', "SELECT injection_points_detach('$confirm_point');");
	$node->safe_psql('postgres', "SELECT pg_cancel_backend($x_pid);");
	$build_x->query('SELECT 1');
	like($build_x->{stderr}, qr/canceling statement due to user request/,
		'abort: X is cancelled');
	$build_x->quit;

	$build_y->query('SELECT 1;');
	unlike($build_y->{stderr}, qr/ERROR/, 'abort: Y completes once X aborts')
	  or diag("stderr: $build_y->{stderr}");
	$build_y->quit;
	is(y_index_count(), '1', 'abort: Y\'s index exists');
	$node->safe_psql('wait_y', 'DROP INDEX IF EXISTS y_idx;');
}

$node->stop;

done_testing();
