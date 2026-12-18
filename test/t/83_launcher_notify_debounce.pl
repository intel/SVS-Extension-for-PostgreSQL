# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: PostgreSQL

# 83_launcher_notify_debounce.pl: a burst of NOTIFYs from an unprivileged
# role in svs.launcher_database is coalesced into a bounded number of
# launcher reconcile passes, and a catalog change made during such a burst
# still reaches the published grant promptly.
#
# Every reconcile pass calls PublishCpuGrants(), which carries the
# "svs-build-thread-grant-publish" injection point.  Attached in 'notice'
# mode it logs one line per pass, which this file counts.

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

# Must match VAMANA_LAUNCHER_MIN_PASS_INTERVAL_MS in src/vamanalauncher.c.
my $min_pass_interval_ms = 100;

# Passes not caused by the burst (a worker-death or kick wake, the naptime
# timeout) plus the pass straddling the start of the measured window.
my $pass_slack = 5;

my $node = PostgreSQL::Test::Cluster->new('launcher_notify_debounce');
$node->init;
$node->append_conf('postgresql.conf', "shared_preload_libraries = 'svs'");
$node->append_conf('postgresql.conf', "wal_level = logical");
$node->append_conf('postgresql.conf', "max_wal_senders = 10");
$node->append_conf('postgresql.conf', "max_replication_slots = 16");
$node->append_conf('postgresql.conf', "svs.launcher_database = 'postgres'");
$node->append_conf('postgresql.conf', "log_min_messages = notice");
$node->start;

$node->safe_psql('postgres', "CREATE EXTENSION vector;");
$node->safe_psql('postgres', "CREATE EXTENSION svs;");
$node->safe_psql('postgres', "CREATE EXTENSION injection_points;");
$node->safe_psql('postgres', "CREATE ROLE notifier LOGIN;");
$node->safe_psql('postgres',
	"INSERT INTO vamana_databases (datname, enabled) "
  . "VALUES ('postgres', true);");

my $worker_pid = wait_for_worker_db($node, 'postgres', 30);
ok($worker_pid =~ /^\d+$/, 'postgres worker is running');

# A database publishes a nonzero search-thread grant only once it has a vamana
# index.
$node->safe_psql('postgres', qq(
	CREATE TABLE idx_seed (id serial PRIMARY KEY, val vector(3));
	INSERT INTO idx_seed (val) VALUES ('[0,0,0]'), ('[1,1,1]');
	CREATE INDEX idx_seed_idx ON idx_seed USING vamana (val vector_l2_ops);
));

$node->safe_psql('postgres',
	"SELECT injection_points_attach("
  . "'svs-build-thread-grant-publish', 'notice');");

sub reconcile_passes_since
{
	my ($offset) = @_;
	my $log = slurp_file($node->logfile, $offset);

	my $marker = 'notice triggered for injection point '
	  . 'svs-build-thread-grant-publish';

	return scalar(() = $log =~ /\Q$marker\E/g);
}

# One NOTIFY per committed transaction, paced so that without a debounce each
# commit is delivered to an idle launcher and costs a pass of its own.
sub notify_burst_sql
{
	my ($count) = @_;

	return qq(DO \$\$
BEGIN
	FOR i IN 1..$count LOOP
		PERFORM pg_notify('vamana_databases_changed', '');
		COMMIT;
		PERFORM pg_sleep(0.001);
	END LOOP;
END
\$\$;);
}

# ---------------------------------------------------------------------------
# 1. A NOTIFY burst costs at most one pass per minimum interval.
# ---------------------------------------------------------------------------
{
	my $burst = 1000;
	my $offset = -s $node->logfile;
	my $t0 = [gettimeofday];

	$node->safe_psql('postgres', notify_burst_sql($burst),
		extra_params => [ '-U', 'notifier' ]);

	# Let the pass covering the burst's last wakes run before counting.
	usleep(2 * $min_pass_interval_ms * 1000);

	my $elapsed_ms = tv_interval($t0) * 1000;
	my $passes = reconcile_passes_since($offset);
	my $bound = int($elapsed_ms / $min_pass_interval_ms) + $pass_slack;

	cmp_ok($passes, '>', 0,
		'NOTIFY burst from an unprivileged role wakes the launcher');
	cmp_ok($passes, '<=', $bound,
		sprintf('%d NOTIFYs over %.0f ms cost %d reconcile passes, bound %d',
			$burst, $elapsed_ms, $passes, $bound));
}

# ---------------------------------------------------------------------------
# 2. A grant change made during a burst still publishes promptly.
# ---------------------------------------------------------------------------
{
	my $flood = $node->background_psql('postgres',
		extra_params => [ '-U', 'notifier' ]);

	$flood->query_until(qr/flood_started/,
		"\\echo flood_started\n" . notify_burst_sql(3000) . "\n");

	$node->safe_psql('postgres',
		"UPDATE vamana_databases SET search_num_threads = 3 "
	  . "WHERE datname = 'postgres';");

	my $t0 = [gettimeofday];
	my $desired = '';

	while (tv_interval($t0) < 10)
	{
		$desired = $node->safe_psql('postgres',
			"SELECT search_threads_desired FROM pg_stat_vamana_worker w "
		  . "JOIN pg_database d ON d.oid = w.db_oid "
		  . "WHERE d.datname = 'postgres';");
		last if $desired eq '3';
		usleep(10_000);
	}

	is($desired, '3',
		'search_num_threads change publishes during a NOTIFY burst');
	cmp_ok(tv_interval($t0) * 1000, '<', 2000,
		'grant published within 2s while the burst runs');

	$flood->quit;
}

$node->safe_psql('postgres',
	"SELECT injection_points_detach('svs-build-thread-grant-publish');");

$node->stop;
done_testing();
