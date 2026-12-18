# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: PostgreSQL

# 60_launcher_registration_backoff.pl -- a worker registration the postmaster
# refuses is retried on the launcher's backoff schedule.
#
# When max_worker_processes is exhausted, RegisterDynamicBackgroundWorker()
# fails and the launcher has no worker to wait on.  The refusal is charged to a
# per-database retry backoff of its own, separate from crash backoff, so a burst
# of launcher wakes (any NOTIFY in the launcher database is one) cannot turn into
# a burst of "could not register" log lines, and the launcher's nap is cut to the
# time left in the backoff, so a database that failed while the pool was full is
# registered promptly once the pool frees even if nothing wakes the launcher.
# The refusals are forgotten once the registration succeeds, so a restart
# requested afterwards is not delayed by them.
#
# The pool is exhausted with the parked search slots of svs_cpu_slots_test
# rather than with enrolled databases: releasing them does not wake the
# launcher, which is what the recovery case needs.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(time usleep);

use FindBin qw($Bin);
use lib "$Bin/../perl";
use VamanaTestUtils qw(:all);

# Databases enrolled before the pool is exhausted, each holding one worker.
my $ENROLLED = 4;

# Notifies sent in the burst.  Each is its own transaction and so its own
# wake; without backoff the launcher logs once per wake per failing database.
my $BURST = 1500;

# Registration failures tolerated for one database over the burst window.  The
# schedule allows an attempt at the start and then after 2 s and 4 s of
# backoff, and the window is a few seconds, so this leaves room for jitter
# while staying orders of magnitude under one-per-wake.
my $MAX_FAILURE_LINES = 5;

# Refusals to accumulate before the pool is freed.  The fourth refusal puts the
# next retry 16 s out, well past the restart bound at the end of the file.
my $REFUSALS_BEFORE_RELEASE = 4;

# The unthrottled recovery path waits for the 180 s fallback nap.
my $RECOVERY_BOUND_SECS = 60;

my $node = PostgreSQL::Test::Cluster->new('launcher_registration_backoff');
$node->init;
$node->append_conf('postgresql.conf', "shared_preload_libraries = 'svs'");
$node->append_conf('postgresql.conf', "wal_level = logical");
$node->append_conf('postgresql.conf', "max_replication_slots = 20");
$node->append_conf('postgresql.conf', "max_wal_senders = 20");
$node->append_conf('postgresql.conf', "max_worker_processes = 8");
$node->append_conf('postgresql.conf', "svs.launcher_database = 'postgres'");
$node->append_conf('postgresql.conf', "svs.max_search_work_mem = '2GB'");
$node->append_conf('postgresql.conf', "svs.max_residency_memory = '2GB'");
$node->start;

$node->safe_psql('postgres', "CREATE EXTENSION vector;");
$node->safe_psql('postgres', "CREATE EXTENSION svs;");
$node->safe_psql('postgres', "CREATE EXTENSION svs_cpu_slots_test;");

for my $i (1 .. $ENROLLED + 1)
{
    $node->safe_psql('postgres', "CREATE DATABASE regdb$i;");
}

# ---------------------------------------------------------------------------
# Number of "could not register" lines for $db written to the server log after
# byte offset $offset.
# ---------------------------------------------------------------------------
sub failure_lines
{
    my ($db, $offset) = @_;
    my $log = PostgreSQL::Test::Utils::slurp_file($node->logfile, $offset);
    my @lines = $log =~ /could not register worker for database "$db"/g;
    return scalar @lines;
}

for my $i (1 .. $ENROLLED)
{
    $node->safe_psql('postgres',
        "INSERT INTO vamana_databases (datname, enabled) VALUES ('regdb$i', true);");
    my $pid = wait_for_worker_db($node, "regdb$i", 60);
    ok($pid =~ /^\d+$/, "worker for regdb$i running before the pool is exhausted");
}

# Asking for more slots than are free takes every free one.
my $holder = $node->background_psql('postgres');
my $held = $holder->query_safe('SELECT svs_slot_resize(8);');
chomp $held;
ok($held =~ /^\d+$/ && $held > 0 && $held < 8,
    "parked search slots take every free worker slot (held $held)");

my $enroll_offset = -s $node->logfile;
$node->safe_psql('postgres',
    "INSERT INTO vamana_databases (datname, enabled) VALUES ('regdb5', true);");
ok($node->wait_for_log(qr/could not register worker for database "regdb5"/, $enroll_offset),
    'registration failure is logged for the database that does not fit');

# ---------------------------------------------------------------------------
# A burst of launcher wakes while the pool stays exhausted.
# ---------------------------------------------------------------------------
my $burst_offset = -s $node->logfile;
my $burst_sql = join("\n", map { "SELECT pg_notify('wake', '$_');" } 1 .. $BURST);
$node->psql('postgres', $burst_sql);
sleep 2;

my $lines = failure_lines('regdb5', $burst_offset);
cmp_ok($lines, '<=', $MAX_FAILURE_LINES,
    "$BURST launcher wakes produce at most $MAX_FAILURE_LINES registration failure lines (saw $lines)");

# Let the refusals run up their delay (2 s, 4 s, 8 s, ...) so that a restart
# requested after the registration succeeds would be visibly held back if the
# refusals were still counted against it.
my $refusals = 0;
for my $i (1 .. 120)
{
    $refusals = failure_lines('regdb5', $enroll_offset);
    last if $refusals >= $REFUSALS_BEFORE_RELEASE;
    usleep(500_000);
}
cmp_ok($refusals, '>=', $REFUSALS_BEFORE_RELEASE,
    "registration for regdb5 is refused $REFUSALS_BEFORE_RELEASE times before the pool frees");

# ---------------------------------------------------------------------------
# The pool frees without waking the launcher.
# ---------------------------------------------------------------------------
$holder->query_safe('SELECT svs_slot_release_all();');
my $t0 = time();
my $pid = wait_for_worker_db($node, 'regdb5', 2 * $RECOVERY_BOUND_SECS);
my $elapsed = sprintf("%.1f", time() - $t0);
ok($pid =~ /^\d+$/ && $elapsed < $RECOVERY_BOUND_SECS,
    "worker for regdb5 running ${elapsed}s after the pool freed (bound ${RECOVERY_BOUND_SECS}s)");

my $new_pid = $pid;
$node->safe_psql('postgres', "SELECT svs_restart_worker('regdb5');");
for my $i (1 .. 25)
{
    usleep(200_000);
    $new_pid = $node->safe_psql('postgres',
        "SELECT pid FROM pg_stat_activity "
      . "WHERE backend_type = 'vamana worker' AND datname = 'regdb5';");
    chomp $new_pid;
    last if $new_pid =~ /^\d+$/ && $new_pid ne $pid;
}
ok($new_pid =~ /^\d+$/ && $new_pid ne $pid,
    'a restart after the registration succeeded is not held back by the earlier refusals (new pid within 5 s)');

$holder->quit;
$node->stop;

done_testing();
