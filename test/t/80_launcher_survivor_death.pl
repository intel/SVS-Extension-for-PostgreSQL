# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: PostgreSQL

# 80_launcher_survivor_death.pl -- a worker that outlived a launcher restart and
# then dies on its own is noticed promptly and charged to the backoff.
#
# A restarted launcher holds no BackgroundWorkerHandle for such a survivor, and
# the postmaster's exit notification went to the launcher that registered it, so
# neither the ledger's crash accounting nor the notification wake reaches the
# new launcher.  The worker reports its own exit instead: it charges the death
# to the backoff (unless the launcher asked it to stop) and kicks the launcher.
#
# Each case runs on a fresh cluster so the failure count of one cannot leak
# into the next.  The launcher is held at its reconcile entry with an injection
# point where the test needs the state in the moment between the death and the
# respawn; otherwise the replacement is awaited for a bound far below the
# launcher's three-minute fallback naptime.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep time);

use FindBin qw($Bin);
use lib "$Bin/../perl";
use VamanaTestUtils qw(:all);

if (($ENV{enable_injection_points} // 'no') ne 'yes')
{
    plan skip_all => 'server not built with --enable-injection-points';
}

# Far below the launcher's fallback naptime, far above a kick-driven respawn.
my $REPLACEMENT_SECS = 30;

# A survivor younger than this when it dies is a crash-loop iteration, not a
# recovery, so its death must leave the database backing off.
my $YOUNG_SECS = 8;

sub launcher_pid
{
    my ($node) = @_;
    my $pid = $node->safe_psql('postgres',
        "SELECT pid FROM pg_stat_activity WHERE backend_type = 'vamana launcher' LIMIT 1;");
    chomp $pid;
    return $pid;
}

sub worker_state
{
    my ($node) = @_;
    my $state = $node->safe_psql('postgres',
        "SELECT worker_state FROM pg_stat_vamana_worker "
      . "WHERE db_oid = (SELECT oid FROM pg_database WHERE datname = 'postgres');");
    chomp $state;
    return $state;
}

# Poll until $cond returns true or $secs elapse; true if it did.
sub poll
{
    my ($secs, $cond) = @_;
    my $end = time + $secs;
    while (time < $end)
    {
        return 1 if $cond->();
        usleep(100_000);
    }
    return $cond->() ? 1 : 0;
}

# A pid different from $old that names a running worker, or ''.
sub replacement_worker
{
    my ($node, $old) = @_;
    my $found = '';
    poll($REPLACEMENT_SECS, sub {
        my $pid = $node->safe_psql('postgres',
            "SELECT pid FROM pg_stat_activity "
          . "WHERE backend_type = 'vamana worker' AND datname = 'postgres' LIMIT 1;");
        chomp $pid;
        $found = $pid if $pid =~ /^\d+$/ && $pid ne $old;
        return $found ne '';
    });
    return $found;
}

# A cluster whose only worker is a survivor of a launcher restart.  Returns the
# node, the survivor's pid and the time it was first seen running.
sub survivor_node
{
    my ($name) = @_;
    my $node = PostgreSQL::Test::Cluster->new($name);
    $node->init;
    $node->append_conf('postgresql.conf', "shared_preload_libraries = 'svs'");
    $node->append_conf('postgresql.conf', "wal_level = logical");
    $node->append_conf('postgresql.conf', "max_replication_slots = 10");
    $node->append_conf('postgresql.conf', "max_wal_senders = 10");
    $node->append_conf('postgresql.conf', "svs.launcher_database = 'postgres'");
    $node->append_conf('postgresql.conf', "svs.worker_restart_time = 1");
    $node->start;

    $node->safe_psql('postgres', "CREATE EXTENSION vector;");
    $node->safe_psql('postgres', "CREATE EXTENSION svs;");
    $node->safe_psql('postgres', "CREATE EXTENSION injection_points;");
    $node->safe_psql('postgres',
        "INSERT INTO vamana_databases (datname, enabled) VALUES ('postgres', true);");

    my $w1 = wait_for_worker_db($node, 'postgres', 40);
    my $seen = time;
    ok($w1 =~ /^\d+$/, "$name: worker running before the launcher restart (pid=$w1)");

    # SIGTERM, not SIGKILL: the launcher exits with status 1 and the postmaster
    # restarts only it; SIGKILL would restart the whole cluster and take the
    # worker with it.
    my $l1 = launcher_pid($node);
    kill('TERM', $l1) or die "kill TERM $l1: $!";
    my $l2 = '';
    poll(60, sub {
        $l2 = launcher_pid($node);
        return $l2 =~ /^\d+$/ && $l2 ne $l1;
    });
    ok($l2 =~ /^\d+$/ && $l2 ne $l1,
        "$name: postmaster restarted the launcher (pid $l1 -> $l2)");

    my $survivor = $node->safe_psql('postgres',
        "SELECT pid FROM pg_stat_activity "
      . "WHERE backend_type = 'vamana worker' AND datname = 'postgres' LIMIT 1;");
    chomp $survivor;
    is($survivor, $w1, "$name: the worker survived the launcher restart");

    # Let the new launcher finish its first reconcile and go back to sleep, so
    # the death below is not noticed by an unrelated wake.
    usleep(3_000_000);

    return ($node, $w1, $seen);
}

# ===========================================================================
# An uncaught ERROR in the survivor wakes the launcher and leaves the database
# backing off, and a replacement follows.
# ===========================================================================
{
    my ($node, $w1, $seen) = survivor_node('survivor_error');
    my $point = 'vamana-launcher-before-reconcile';

    # Hold the launcher at the top of its next reconcile, so the state between
    # the death and the respawn can be read.
    $node->safe_psql('postgres',
        "SELECT injection_points_attach('$point', 'wait');");

    my $log_pos = -s $node->logfile;
    $node->safe_psql('postgres',
        "SELECT injection_points_attach('vamana-worker-tick-crash', 'error');");
    $node->wait_for_log(
        qr/error triggered for injection point vamana-worker-tick-crash/,
        $log_pos);
    $node->safe_psql('postgres',
        "SELECT injection_points_detach('vamana-worker-tick-crash');");
    my $uptime = sprintf('%.1f', time - $seen);

    ok(poll($REPLACEMENT_SECS, sub {
            my $held = $node->safe_psql('postgres',
                "SELECT count(*) FROM pg_stat_activity "
              . "WHERE backend_type = 'vamana launcher' AND wait_event = '$point';");
            chomp $held;
            return $held eq '1';
        }),
        'the death of a survivor wakes the launcher')
      or diag("launcher never reached its reconcile within ${REPLACEMENT_SECS}s of "
            . "the survivor's death; launcher state:\n"
            . $node->safe_psql('postgres',
                "SELECT pid, state, wait_event_type, wait_event FROM pg_stat_activity "
              . "WHERE backend_type = 'vamana launcher';"));

    if ($uptime < $YOUNG_SECS)
    {
        # The ERROR exit leaves the dead worker's pid in place; once its
        # heartbeat ages out the view reports hung unless a failure was charged.
        poll(15, sub { worker_state($node) ne 'running' });
        is(worker_state($node), 'backoff',
            "a survivor that died young is charged to the backoff (uptime ${uptime}s)");
    }
    else
    {
        diag("survivor lived ${uptime}s, past the backoff dwell: skipping the failure-count check");
    }

    # Detach before waking so the replacement's own kick cannot hold the
    # launcher at the point a second time.  The wake finds no waiter when the
    # launcher never got there, which the check above already reported.
    $node->safe_psql('postgres', "SELECT injection_points_detach('$point');");
    $node->psql('postgres', "SELECT injection_points_wakeup('$point');");

    my $w2 = replacement_worker($node, $w1);
    ok($w2 ne '', "a replacement worker starts within ${REPLACEMENT_SECS}s (pid=$w2)")
      or diag("no replacement for dead survivor $w1; worker state: " . worker_state($node));

    $node->stop;
}

# ===========================================================================
# A graceful exit (pg_terminate_backend) is noticed just the same.
# ===========================================================================
{
    my ($node, $w1) = survivor_node('survivor_terminate');

    $node->safe_psql('postgres', "SELECT pg_terminate_backend($w1);");

    my $w2 = replacement_worker($node, $w1);
    ok($w2 ne '',
        "a terminated survivor is replaced within ${REPLACEMENT_SECS}s (pid=$w2)")
      or diag("no replacement for terminated survivor $w1; worker state: "
            . worker_state($node));

    $node->stop;
}

# ===========================================================================
# A stop the launcher asked for is not a failure.
# ===========================================================================
{
    my ($node, $w1) = survivor_node('survivor_pause');

    $node->safe_psql('postgres',
        "UPDATE vamana_databases SET enabled = false WHERE datname = 'postgres';");

    ok(poll($REPLACEMENT_SECS, sub { !kill(0, $w1) }),
        'pausing the database stops the survivor');

    isnt(worker_state($node), 'backoff',
        'a requested stop is not charged to the backoff');

    $node->stop;
}

done_testing();
