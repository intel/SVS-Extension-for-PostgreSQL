# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: PostgreSQL

# 59_abort_override_restore.pl: a vamana_databases write that aborts after its
# overrides were drained into shared memory must leave the live overrides at
# their committed values.
#
# The row trigger queues each written row and the PRE_COMMIT callback writes
# the row's residency_memory and search_work_mem into the database's live
# shared-memory entry before admission runs.  A write that then fails
# admission, or a later statement in the same transaction that does, aborts
# the transaction, and the entry must not keep the aborted values.
#
# The launcher republishes every row's overrides on each pass, which would
# hide the stale value, so it is parked before its reconcile for the checks.
# search_work_mem_limit in pg_stat_vamana_worker reports the live override.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep);

use FindBin qw($Bin);
use lib "$Bin/../perl";
use VamanaTestUtils qw(:all);

if (($ENV{enable_injection_points} // 'no') ne 'yes')
{
    plan skip_all => 'injection points not supported by this build';
}

my $POINT = 'vamana-launcher-before-reconcile';

my $node = PostgreSQL::Test::Cluster->new('abort_override_restore');
$node->init;
$node->append_conf('postgresql.conf', "shared_preload_libraries = 'svs'");
$node->append_conf('postgresql.conf', "wal_level = logical");
$node->append_conf('postgresql.conf', "max_replication_slots = 10");
$node->append_conf('postgresql.conf', "max_wal_senders = 10");
$node->append_conf('postgresql.conf', "svs.launcher_database = 'postgres'");
$node->append_conf('postgresql.conf', "svs.max_residency_memory = '300MB'");
$node->append_conf('postgresql.conf', "svs.max_search_work_mem = '1000MB'");
$node->start;

$node->safe_psql('postgres', "CREATE EXTENSION vector;");
$node->safe_psql('postgres', "CREATE EXTENSION svs;");
$node->safe_psql('postgres', "CREATE EXTENSION injection_points;");
$node->safe_psql('postgres', "CREATE DATABASE abort_a;");
$node->safe_psql('postgres', "CREATE DATABASE abort_b;");

$node->safe_psql('postgres', qq{
    INSERT INTO vamana_databases (datname, enabled, residency_memory, search_work_mem) VALUES
        ('abort_a', true, 100, 128),
        ('abort_b', true, 100, 64);
});

# search_work_mem_limit of a database, polled until its slot is visible.
sub search_limit
{
    my ($db) = @_;
    for (1 .. 60)
    {
        my $v = $node->safe_psql('postgres', qq{
            SELECT search_work_mem_limit FROM pg_stat_vamana_worker
             WHERE db_oid = (SELECT oid FROM pg_database WHERE datname = '$db');
        });
        return $v if $v ne '';
        usleep(500_000);
    }
    return '';
}

is(search_limit('abort_a'), 134217728, 'abort_a starts at its committed 128MB');
is(search_limit('abort_b'), 67108864, 'abort_b starts at its committed 64MB');

# Park the launcher: a committed write wakes it onto the injection point, so
# its republish cannot run until the point is released.
$node->safe_psql('postgres', "SELECT injection_points_attach('$POINT', 'wait');");
$node->safe_psql('postgres',
    "UPDATE vamana_databases SET search_num_threads = 2 WHERE datname = 'abort_a';");
$node->wait_for_event('vamana launcher', $POINT);

# Case 1: the write itself fails admission.  The new residency_memory exceeds
# svs.max_residency_memory, after the new search_work_mem was already written.
my ($ret, $out, $err) = $node->psql('postgres', qq{
    UPDATE vamana_databases SET residency_memory = 5000, search_work_mem = 32
     WHERE datname = 'abort_a';
});
isnt($ret, 0, 'the over-ceiling residency_memory UPDATE fails');
like($err, qr/would exceed svs\.max_residency_memory/, 'it fails admission');
is(search_limit('abort_a'), 134217728,
    'a write that fails admission leaves the live search_work_mem at its committed value');

# Case 2: a later statement in the same transaction fails.  The first
# statement's override is drained before the second statement's admission
# fails, so it must be rolled back too.
($ret, $out, $err) = $node->psql('postgres', qq{
    BEGIN;
    UPDATE vamana_databases SET search_work_mem = 16 WHERE datname = 'abort_a';
    UPDATE vamana_databases SET residency_memory = 5000 WHERE datname = 'abort_b';
    COMMIT;
});
isnt($ret, 0, 'the two-statement transaction fails');
like($err, qr/would exceed svs\.max_residency_memory/, 'it fails admission on the second row');
is(search_limit('abort_a'), 134217728,
    'the first statement\'s search_work_mem does not outlive the aborted transaction');
is(search_limit('abort_b'), 67108864,
    'the failing row\'s own search_work_mem is unchanged');

# Case 3: the committed value must not be lost when the write succeeds.
$node->safe_psql('postgres',
    "UPDATE vamana_databases SET search_work_mem = 256 WHERE datname = 'abort_a';");
is(search_limit('abort_a'), 268435456, 'a committed write reaches the live entry');

$node->safe_psql('postgres', "SELECT injection_points_detach('$POINT');");
$node->safe_psql('postgres', "SELECT injection_points_wakeup('$POINT');");

$node->stop;
done_testing();
