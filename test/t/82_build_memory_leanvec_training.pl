# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: PostgreSQL

# 82_build_memory_leanvec_training.pl -- the build memory gate must reserve at
# least the memory of LeanVec's training step, which holds two dimensions x
# dimensions float matrices regardless of row count. SVS refuses to build
# LeanVec storage on hardware that lacks the required instruction set; run
# this file only on hardware that supports it.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

use FindBin qw($Bin);
use lib "$Bin/../perl";
use VamanaTestUtils qw(:all);
use List::Util qw(min max);

my $dimensions = 8192;
my $rows = 600;
my $svd_matrices_bytes = 2 * $dimensions * $dimensions * 4;
my $one_mb_below_svd_matrices = $svd_matrices_bytes / 1024 / 1024 - 1;
my $leanvec_build = "CREATE INDEX leanvec_idx ON leanvec_tbl USING vamana (val vector_l2_ops) "
  . "WITH (compression_type = 1);";

my $mib = 1024 * 1024;

sub next_power_of_two
{
	my ($n) = @_;
	my $power = 1;

	$power <<= 1 while $power < $n;
	return $power;
}

sub previous_power_of_two
{
	my ($n) = @_;
	my $power = 1;

	$power <<= 1 while $power * 2 <= $n;
	return $power;
}

sub parse_build_estimate
{
	my ($log) = @_;
	my %estimate;

	@estimate{qw(graph data metadata residency raw training block phase peak)} = $log =~
	  /graphBytes (\d+), dataBytes (\d+), metadataBytes (\d+); residency (\d+), rawBuffer (\d+), trainingPeak (\d+), blockBytes (\d+); peak phase ([a-z -]+), buildPeak \(margined\) (\d+) bytes/;
	return %estimate;
}

sub expected_leanvec_build_peak
{
	my ($rows, $dims, $reduced, $degree, %e) = @_;
	my $sample = min($rows, 100000);
	my $copies = $sample * 8 <= $dims * 5 ? 3 : 2;
	my $projection = 8 * $dims * $reduced;
	my $batch = min($rows, min(max(int($rows / 10), 1000), 1000000));
	my $per_block = int($e{block} / (4 * $reduced));
	$per_block = $per_block == 0 ? 1 : previous_power_of_two($per_block);
	my $blocks = int(($rows + $per_block - 1) / $per_block);
	my $peak = max(
		4 * $rows * $dims + $copies * 4 * $sample * $dims + 8 * $dims * $dims,
		$e{raw} + 4 * $sample * $dims + 4 * $dims * $dims + 4 * $dims * $reduced,
		$e{raw} + 12 * $dims * $reduced,
		$e{raw} + $projection + $blocks * $per_block * 4 * $reduced + 4 * $batch * ($dims + $reduced),
		$e{raw} + $projection + $e{data} + $blocks * $per_block * 4 * $reduced,
		$e{raw} + $projection + $e{residency},
		$e{raw} + $projection + $e{data} + $e{graph} + 48 * next_power_of_two(2 * $rows)
		  + int(($degree - 4) * 61 * $mib / 80));

	return $peak + max(int($peak / 12), 100 * $mib);
}

my $node = PostgreSQL::Test::Cluster->new('build_memory_leanvec_training');
$node->init;
$node->append_conf('postgresql.conf', "shared_preload_libraries = 'vector,svs'");
$node->append_conf('postgresql.conf', "svs.launcher_database = 'postgres'");
$node->append_conf('postgresql.conf', "wal_level = logical");
$node->append_conf('postgresql.conf', "max_replication_slots = 10");
$node->append_conf('postgresql.conf', "max_wal_senders = 10");
$node->append_conf('postgresql.conf', "svs.max_build_memory = '${one_mb_below_svd_matrices}MB'");
$node->append_conf('postgresql.conf', "svs.max_residency_memory = '4096MB'");
$node->append_conf('postgresql.conf', "svs.default_residency_memory = '2048MB'");
$node->append_conf('postgresql.conf', "log_min_messages = debug1");
$node->start;

$node->safe_psql('postgres', "CREATE EXTENSION vector;");
$node->safe_psql('postgres', "CREATE EXTENSION svs;");
$node->safe_psql('postgres',
	"INSERT INTO vamana_databases (datname, enabled) VALUES ('postgres', true);");
wait_for_worker($node);

$node->safe_psql('postgres', qq(
	CREATE TABLE leanvec_tbl (id serial PRIMARY KEY, val vector($dimensions));
	INSERT INTO leanvec_tbl (val)
		SELECT ARRAY(SELECT random() FROM generate_series(1, $dimensions))::vector
		FROM generate_series(1, $rows);
	ANALYZE leanvec_tbl;
));

my ($ret, $stdout, $stderr) = $node->psql('postgres', $leanvec_build);
isnt($ret, 0,
	'a LeanVec build is refused when svs.max_build_memory is below its two training matrices');
like($stderr, qr/would exceed svs\.max_build_memory/,
	'the refusal comes from the build memory gate')
  or diag("stderr: $stderr");

$node->safe_psql('postgres', "ALTER SYSTEM SET svs.max_build_memory = '4096MB';");
$node->reload;

my $log_pos = length($node->log_content());
($ret, $stdout, $stderr) = $node->psql('postgres', $leanvec_build);
is($ret, 0, 'the same build succeeds once svs.max_build_memory is raised')
  or diag("stderr: $stderr");

my ($build_peak) = substr($node->log_content(), $log_pos) =~ /buildPeak \(margined\) (\d+) bytes/;
ok(defined $build_peak, 'the build logged its memory estimate');
cmp_ok($build_peak, '>=', $svd_matrices_bytes,
	'the reserved build peak covers the two training matrices');

my %estimate = parse_build_estimate(substr($node->log_content(), $log_pos));
ok(defined $estimate{block}, 'the build logged its full memory estimate');
ok($estimate{block} > 0 && ($estimate{block} & ($estimate{block} - 1)) == 0,
	'the block size SVS reported is a nonzero power of two')
  or diag("blockBytes: $estimate{block}");
is($estimate{peak}, expected_leanvec_build_peak($rows, $dimensions, $dimensions / 2, 64, %estimate),
	'the logged build peak matches the LeanVec phase formula for the logged inputs');

my $wide_dimensions = 16000;
my $wide_rows = 600;
my $assembly_bytes = $wide_rows * $wide_dimensions * 4 + 12 * $wide_dimensions * $wide_dimensions;
my $one_mb_below_assembly = int($assembly_bytes / 1024 / 1024) - 1;

$node->safe_psql('postgres', qq(
	CREATE TABLE assembly_tbl (id serial PRIMARY KEY, val vector($wide_dimensions));
	INSERT INTO assembly_tbl (val)
		SELECT ARRAY(SELECT random() FROM generate_series(1, $wide_dimensions))::vector
		FROM generate_series(1, $wide_rows);
	ANALYZE assembly_tbl;
));
$node->safe_psql('postgres',
	"ALTER SYSTEM SET svs.max_build_memory = '${one_mb_below_assembly}MB';");
$node->reload;

$log_pos = length($node->log_content());
($ret, $stdout, $stderr) = $node->psql('postgres',
	"CREATE INDEX assembly_idx ON assembly_tbl USING vamana (val vector_l2_ops) "
	  . "WITH (compression_type = 1, leanvec_dims = $wide_dimensions);");
isnt($ret, 0,
	'a LeanVec build is refused when svs.max_build_memory is below its matrix assembly');
like($stderr, qr/would exceed svs\.max_build_memory/,
	'the matrix assembly refusal comes from the build memory gate')
  or diag("stderr: $stderr");
like(substr($node->log_content(), $log_pos), qr/peak phase matrix assembly/,
	'the estimate names matrix assembly as its peak phase');

my ($requested) = $stderr =~ /Requested (\d+) bytes/;
ok(defined $requested, 'the refusal reports the requested build peak');
my $floor_mb = int($requested / $mib);
my $assembly_build = "CREATE INDEX assembly_idx ON assembly_tbl USING vamana (val vector_l2_ops) "
  . "WITH (compression_type = 1, leanvec_dims = $wide_dimensions);";

$node->safe_psql('postgres', "ALTER SYSTEM SET svs.max_build_memory = '${floor_mb}MB';");
$node->reload;
($ret, $stdout, $stderr) = $node->psql('postgres', $assembly_build);
isnt($ret, 0, 'a limit just below the build estimate refuses the build');

$node->safe_psql('postgres',
	"ALTER SYSTEM SET svs.max_build_memory = '" . ($floor_mb + 1) . "MB';");
$node->reload;
($ret, $stdout, $stderr) = $node->psql('postgres', $assembly_build);
is($ret, 0, 'a limit just above the build estimate admits the build')
  or diag("stderr: $stderr");

$node->stop;
done_testing();
