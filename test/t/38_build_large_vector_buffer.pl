# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: PostgreSQL

# The build vector buffer must allocate and grow past MaxAllocSize (1 GiB).
# Case 1 crosses it at the initial allocation, case 2 through doubling growth.
#
# Not covered: the TID buffer and mapping (four call sites in vamanabuild.c)
# and the id array in VamanaRunSVSBuild also use huge allocation. They cross
# MaxAllocSize only at about 130 million rows, which no test reaches.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(time);

use FindBin qw($Bin);
use lib "$Bin/../perl";
use VamanaTestUtils qw(:all);

my $node = PostgreSQL::Test::Cluster->new('build_large_vector_buffer');
$node->init;
$node->append_conf('postgresql.conf', "shared_preload_libraries = 'vector,svs'");
$node->append_conf('postgresql.conf', "svs.launcher_database = 'postgres'");
$node->append_conf('postgresql.conf', "wal_level = logical");
$node->append_conf('postgresql.conf', "max_replication_slots = 10");
$node->append_conf('postgresql.conf', "max_wal_senders = 10");
$node->append_conf('postgresql.conf', "svs.max_build_memory = '4096MB'");
$node->append_conf('postgresql.conf', "svs.max_residency_memory = '16000MB'");
$node->append_conf('postgresql.conf', "svs.default_residency_memory = '16000MB'");
$node->start;

$node->safe_psql('postgres', "CREATE EXTENSION vector;");
$node->safe_psql('postgres', "CREATE EXTENSION svs;");
$node->safe_psql('postgres',
	"INSERT INTO vamana_databases (datname, enabled) VALUES ('postgres', true);");
my $worker_pid = wait_for_worker($node);
ok($worker_pid =~ /^\d+$/, 'worker is running before either case');
my $worker_state = $node->safe_psql('postgres',
	"SELECT worker_state FROM pg_stat_vamana_worker WHERE worker_pid = $worker_pid;");
chomp $worker_state;
is($worker_state, 'running', 'worker reached the running state, not stuck starting');

# Forced reltuples of 174763 makes the initial request 174763 * 1536 * 4
# bytes, just over MaxAllocSize.
{
	my $dim              = 1536;
	my $rows             = 500;
	my $forced_reltuples = 174763;

	$node->safe_psql('postgres', qq(
		CREATE TABLE case1_tbl (id serial PRIMARY KEY, embedding vector($dim));
		INSERT INTO case1_tbl (embedding)
			SELECT (SELECT array_agg(random()) FROM generate_series(1, $dim))::vector
			FROM generate_series(1, $rows);
		ANALYZE case1_tbl;
		UPDATE pg_class SET reltuples = $forced_reltuples
			WHERE oid = 'case1_tbl'::regclass;
	));

	my ($ret, $stdout, $stderr) = $node->psql('postgres',
		"CREATE INDEX case1_idx ON case1_tbl USING vamana (embedding vector_l2_ops);");
	is($ret, 0,
		'case1: CREATE INDEX succeeds when the initial allocation request exceeds MaxAllocSize')
	  or diag("stderr: $stderr");

	my $nn_count = $node->safe_psql('postgres', qq(
		SELECT count(*) FROM (
			SELECT id FROM case1_tbl
			ORDER BY embedding <-> (SELECT embedding FROM case1_tbl LIMIT 1)
			LIMIT 5
		) s;
	));
	chomp $nn_count;
	is($nn_count, '5',
		'case1: the index built over the boundary still serves a nearest-neighbour query');

	$node->safe_psql('postgres', "DROP INDEX IF EXISTS case1_idx;");
	$node->safe_psql('postgres', "DROP TABLE case1_tbl;");
}

# Capacity doubles from 1000 to 16000, then 32000; the 16001st row requests
# 32000 * 16000 * 4 bytes, over MaxAllocSize.
{
	my $dim  = 16000;
	my $rows = 16001;

	my $t_start = time();
	$node->safe_psql('postgres', qq(
		CREATE TABLE case2_tbl (id serial PRIMARY KEY, embedding vector($dim))
			WITH (autovacuum_enabled = false);
	));
	$node->safe_psql('postgres', qq(
		INSERT INTO case2_tbl (embedding)
			SELECT array_fill(i::real, ARRAY[$dim])::vector
			FROM generate_series(1, $rows) i;
	));
	my $t_loaded = time();

	my $reltuples = $node->safe_psql('postgres',
		"SELECT reltuples FROM pg_class WHERE oid = 'case2_tbl'::regclass;");
	chomp $reltuples;
	cmp_ok($reltuples, '<=', 0,
		'case2: the table is never analyzed, so the pre-scan estimate is skipped')
	  or diag("reltuples: $reltuples");

	# Below case 2's real buildPeak (raw buffer alone is ~1.9 GiB at the
	# post-growth capacity of 32000).
	$node->safe_psql('postgres', "ALTER SYSTEM SET svs.max_build_memory = '1024MB';");
	$node->reload;
	my $shown_limit = $node->safe_psql('postgres', "SHOW svs.max_build_memory;");
	chomp $shown_limit;
	is($shown_limit, '1GB', 'case2: the lowered svs.max_build_memory took effect');

	my ($ret, $stdout, $stderr) = $node->psql('postgres',
		"CREATE INDEX case2_idx ON case2_tbl USING vamana (embedding vector_l2_ops);");
	my $t_built = time();
	isnt($ret, 0, 'case2: the build is refused');
	like($stderr, qr/svs\.max_build_memory/,
		'case2: the refusal names svs.max_build_memory, proving the scan and its repalloc completed')
	  or diag("stderr: $stderr");
	unlike($stderr, qr/invalid memory alloc request size/,
		'case2: the refusal is not the plain-allocation-limit error')
	  or diag("stderr: $stderr");

	note(sprintf(
		'case2 wall time: load %.1fs, build attempt %.1fs, total %.1fs',
		$t_loaded - $t_start, $t_built - $t_loaded, $t_built - $t_start));

	$node->safe_psql('postgres', "ALTER SYSTEM SET svs.max_build_memory = '4096MB';");
	$node->reload;

	my $case2_count = $node->safe_psql('postgres',
		"SELECT count(*) FROM pg_indexes WHERE indexname = 'case2_idx';");
	chomp $case2_count;
	is($case2_count, '0', 'case2: the refused build left no index behind');

	$node->safe_psql('postgres', "DROP TABLE case2_tbl;");
}

$node->stop;

done_testing();
