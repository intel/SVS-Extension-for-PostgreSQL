/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: PostgreSQL
 */

/*
 * svs_memory.c
 *
 * See svs_memory.h for the module's contract. This module owns every SVS
 * memory counter and every reservation; nothing outside this file mutates
 * a committed-bytes counter, a reservation record, or re-implements a
 * limit check.
 *
 * Every counter and reservation lives in the per-database VamanaWorkerShmem
 * control block (vamanaworker.h), reached via VamanaWorkerLookupSlot, and in
 * the header's global roll-ups, reached via VamanaWorkerHeader. A
 * check-then-add is atomic under that database's memLock; the header lock
 * additionally guards the global roll-ups it feeds, always acquired after
 * memLock.
 */

#include "postgres.h"

#include <math.h>

#include "commands/dbcommands.h"
#include "common/int.h"
#include "port/pg_bitutils.h"
#include "miscadmin.h"
#include "storage/proc.h"
#include "storage/procarray.h"
#include "storage/shmem.h"
#include "utils/backend_status.h"
#include "utils/errcodes.h"
#include "utils/timestamp.h"

#include "svs_memory.h"
#include "vamanaworker.h"

int			vamana_max_build_memory_mb = 4096;
int			vamana_max_residency_memory_mb = 100;
int			vamana_default_residency_memory_mb = 100;
int			vamana_max_search_work_mem_mb = 100;
int			vamana_default_search_work_mem_mb = 100;

static inline uint64
BuildMemoryCeilingBytes(void)
{
	return (uint64) vamana_max_build_memory_mb * 1024 * 1024;
}

static inline uint64
ResidencyMemoryCeilingBytes(void)
{
	return (uint64) vamana_max_residency_memory_mb * 1024 * 1024;
}

static VamanaWorkerShmem *
LookupEntryOrError(Oid dbOid)
{
	VamanaWorkerShmem *entry = VamanaWorkerLookupSlot(dbOid);

	if (entry == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("database %u has no SVS worker slot reserved", dbOid)));

	return entry;
}

/*
 * Call under entry->memLock; releases it and errors if dbOid was never
 * admitted.
 *
 * residencyBudget stays at exactly 0 for two reasons that call for opposite
 * responses. One is genuinely transient: admission runs as a backend-local
 * pre-commit callback keyed off the enrolling INSERT into vamana_databases,
 * so a slot can exist for a handful of statements, in the enrolling
 * backend's own transaction, before that callback lands.
 *
 * The other is a database that will never spawn a worker because the
 * launcher never saw its enrolling row: the launcher only ever reads
 * vamana_databases from svs.launcher_database's copy of that table, and
 * vamana_databases_queue_reservation (vamana_databases.c) rejects an
 * enrolling INSERT/UPDATE made from any other database unless dbOid
 * already has a reserved slot -- so a *first* enrollment from the wrong
 * database cannot strand one. The "else" branch below is defense-in-depth
 * for the cases that guard cannot see: shmem state that predates it (an
 * unclean restart mid-upgrade), or dbOid carrying no record of which
 * database its own enrolment ran from in general. It is phrased as a
 * follow-up to try if retrying does not resolve the wait, not as a
 * diagnosis.
 */
static void
RequireAdmitted(VamanaWorkerShmem *entry, Oid dbOid)
{
	char	   *dbname;
	bool		isLauncherDatabase;

	if (entry->residencyBudget != 0)
		return;

	dbname = get_database_name(dbOid);
	isLauncherDatabase = dbname != NULL &&
		strcmp(dbname, vamana_launcher_database) == 0;

	LWLockRelease(&entry->memLock);

	if (isLauncherDatabase)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("database %u has not completed SVS memory admission yet", dbOid),
				 errdetail("Admission runs synchronously when the enrolling transaction commits."),
				 errhint("Retry once it has.")));
	else
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("database %u has not completed SVS memory admission yet", dbOid),
				 errdetail("The enrolling INSERT into vamana_databases, or svs_restart_worker(), must run while connected to svs.launcher_database (currently \"%s\"), not database %u; enrolling from any other database is admitted but never gets a worker.",
						   vamana_launcher_database, dbOid),
				 errhint("Retry once the enrolling transaction has committed. If the wait does not clear, re-run the enrolment from svs.launcher_database.")));
}

static SvsMemReservation *
FindReservation(VamanaWorkerShmem *entry, Oid relid)
{
	for (int i = 0; i < VAMANA_MAX_INDEXES; i++)
		if (entry->reservations[i].relid == relid)
			return &entry->reservations[i];
	return NULL;
}

/*
 * Which operation is asking AllocateReservation for a fresh slot, purely to
 * pick the right exhaustion message: a build failing to reserve is the
 * build's own failure, but a load failing to reserve is a read hitting a
 * limit someone else's build (or this database's own resident indexes) is
 * responsible for, and the two must not read as the same failure.
 */
typedef enum SvsAllocationContext
{
	SVS_ALLOC_FOR_BUILD,
	SVS_ALLOC_FOR_LOAD,
} SvsAllocationContext;

/*
 * Call under entry->memLock; releases it and errors if no slot is free.
 *
 * On exhaustion, counts reservations in RESERVED/CONFIRMED/HANDOFF as
 * builds in progress: each is a not-yet-resident reservation that either
 * finishes into RESIDENT or aborts and frees its slot, so waiting on one is
 * a real, if not guaranteed, path to a free slot. RESIDENT and REBUILDING
 * both count on the other side, "steady-state occupancy": a RESIDENT
 * reservation already reached the table's real limit, and a REBUILDING one
 * reused its own already-RESIDENT slot to get there (SvsMemoryReserveBuild
 * never calls this function for a rebuild), so it does not free that slot
 * either way its rebuild ends. The two counts drive the errhint, not the
 * decision to error, which is unconditional on the table being full.
 */
static SvsMemReservation *
AllocateReservation(VamanaWorkerShmem *entry, Oid relid, SvsAllocationContext context)
{
	SvsMemReservation *freeSlot = FindReservation(entry, InvalidOid);

	if (freeSlot == NULL)
	{
		int			buildsInProgress = 0;

		for (int i = 0; i < VAMANA_MAX_INDEXES; i++)
		{
			SvsMemReservationState state = entry->reservations[i].state;

			if (state == SVS_MEM_RESERVED || state == SVS_MEM_CONFIRMED ||
				state == SVS_MEM_HANDOFF)
				buildsInProgress++;
		}

		LWLockRelease(&entry->memLock);

		if (context == SVS_ALLOC_FOR_LOAD)
		{
			if (buildsInProgress > 0)
				ereport(ERROR,
						(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						 errmsg("cannot track index %u for load: too many concurrently tracked SVS indexes in this database", relid),
						 errdetail("VAMANA_MAX_INDEXES (%d) reservation slots are all in use, %d of them by in-progress builds.",
								   VAMANA_MAX_INDEXES, buildsInProgress),
						 errhint("This load did not fail on its own account. Wait for the in-progress builds to finish, or find out who is running them.")));
			else
				ereport(ERROR,
						(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						 errmsg("cannot track index %u for load: too many concurrently tracked SVS indexes in this database", relid),
						 errdetail("VAMANA_MAX_INDEXES (%d) reservation slots are all in use, all of them by resident indexes.",
								   VAMANA_MAX_INDEXES),
						 errhint("This load did not fail on its own account. Reduce the number of indexes on this database, or accept the limit.")));
		}
		else
		{
			if (buildsInProgress > 0)
				ereport(ERROR,
						(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						 errmsg("too many concurrently tracked SVS indexes for this database"),
						 errdetail("VAMANA_MAX_INDEXES (%d) reservation slots are all in use, %d of them by in-progress builds.",
								   VAMANA_MAX_INDEXES, buildsInProgress),
						 errhint("Wait for the in-progress builds to finish, or find out who is running them.")));
			else
				ereport(ERROR,
						(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						 errmsg("too many concurrently tracked SVS indexes for this database"),
						 errdetail("VAMANA_MAX_INDEXES (%d) reservation slots are all in use, all of them by resident indexes.",
								   VAMANA_MAX_INDEXES),
						 errhint("Reduce the number of indexes on this database, or accept the limit.")));
		}
	}

	*freeSlot = (SvsMemReservation) {0};
	freeSlot->relid = relid;
	return freeSlot;
}

static void
FreeReservation(SvsMemReservation *reservation)
{
	reservation->relid = InvalidOid;
}

/*
 * Call under entry->memLock (shared or exclusive). Total real memory this
 * database holds beyond residencyBytesCommitted, from aborted inserts not
 * yet reclaimed by a compaction. A plain scan, not a second counter to keep
 * in step: VAMANA_MAX_INDEXES is small and this is only read on the
 * abort/credit path and the stats view.
 */
static uint64
SumReclaimableBytes(VamanaWorkerShmem *entry)
{
	uint64		total = 0;

	for (int i = 0; i < VAMANA_MAX_INDEXES; i++)
		if (entry->reservations[i].relid != InvalidOid)
			total += entry->reservations[i].reclaimableBytes;

	return total;
}

/*
 * Returns a REBUILDING reservation to RESIDENT at exactly the size it held
 * before the rebuild began, on every path off of REBUILDING other than a
 * successful confirm. residencyBytesCommitted already counts these bytes as
 * resident, and has done so continuously since the RESIDENT -> REBUILDING
 * transition, so this touches only the reservation's own fields, never the
 * counter. Callers release buildPeakBytes against the build counters
 * themselves, immediately before calling this, so this only zeroes the
 * field in place -- a RESIDENT reservation never holds an outstanding build
 * peak, and the reaper must not release the same bytes again on a later
 * cycle.
 */
static void
RestorePriorResidency(VamanaWorkerShmem *entry, SvsMemReservation *reservation)
{
	Assert(reservation->state == SVS_MEM_REBUILDING);
	Assert(reservation->priorResidentBytes <= entry->residencyBytesCommitted);

	reservation->measuredBytes = reservation->priorResidentBytes;
	reservation->priorResidentBytes = 0;
	reservation->ownerPid = 0;
	reservation->buildPeakBytes = 0;
	reservation->state = SVS_MEM_RESIDENT;
}

static SvsMemInsertReservation *
FindFreeInsertReservation(VamanaWorkerShmem *entry)
{
	for (int i = 0; i < SVS_MAX_PENDING_INSERT_RESERVATIONS; i++)
		if (entry->insertReservations[i].relid == InvalidOid)
			return &entry->insertReservations[i];
	return NULL;
}

/* Oldest pending insert reservation for relid, i.e. first reserved. */
static SvsMemInsertReservation *
FindOldestInsertReservation(VamanaWorkerShmem *entry, Oid relid)
{
	SvsMemInsertReservation *oldest = NULL;

	for (int i = 0; i < SVS_MAX_PENDING_INSERT_RESERVATIONS; i++)
	{
		SvsMemInsertReservation *candidate = &entry->insertReservations[i];

		if (candidate->relid != relid)
			continue;
		if (oldest == NULL || candidate->reservedAt < oldest->reservedAt)
			oldest = candidate;
	}
	return oldest;
}

static void
FreeInsertReservation(SvsMemInsertReservation *reservation)
{
	reservation->relid = InvalidOid;
}

static SvsMemInsertReservation *
FindInsertReservationByOwner(VamanaWorkerShmem *entry, Oid relid, int ownerPid)
{
	for (int i = 0; i < SVS_MAX_PENDING_INSERT_RESERVATIONS; i++)
	{
		SvsMemInsertReservation *candidate = &entry->insertReservations[i];

		if (candidate->relid == relid && candidate->ownerPid == ownerPid)
			return candidate;
	}
	return NULL;
}

/*
 * Subtracts amount from *committed, flooring at 0 and warning instead of
 * wrapping negative -- a double-release or a double-unload signal, never a
 * value this module should trust past this point.
 */
static void
SubtractFloored(uint64 *committed, uint64 amount, const char *what)
{
	if (amount > *committed)
	{
		ereport(WARNING,
				(errmsg("SVS memory accounting underflow releasing %s: releasing %llu bytes but only %llu committed",
						what,
						(unsigned long long) amount, (unsigned long long) *committed)));
		*committed = 0;
	}
	else
		*committed -= amount;
}

/* Caller holds entry->memLock. A no-op if relid has no pending insert reservation. */
static void
ReleaseOldestInsertReservation(VamanaWorkerShmem *entry, Oid relid)
{
	SvsMemInsertReservation *reservation = FindOldestInsertReservation(entry, relid);

	if (reservation != NULL)
	{
		SubtractFloored(&entry->residencyBytesCommitted, reservation->deltaBytes,
						 "a released pending insert reservation");
		FreeInsertReservation(reservation);
	}
}

/* Global build ceiling. Caller holds entry->memLock; this also takes the header lock. */
static bool
TryAddGlobalBuildCommitted(uint64 amount)
{
	VamanaWorkerShmemHeader *header = VamanaWorkerHeader();
	bool		fits;

	LWLockAcquire(header->lock, LW_EXCLUSIVE);
	fits = header->totalBuildCommittedGlobal + amount <= BuildMemoryCeilingBytes();
	if (fits)
		header->totalBuildCommittedGlobal += amount;
	LWLockRelease(header->lock);

	return fits;
}

static void
SubtractGlobalBuildCommitted(uint64 amount)
{
	VamanaWorkerShmemHeader *header = VamanaWorkerHeader();

	LWLockAcquire(header->lock, LW_EXCLUSIVE);
	SubtractFloored(&header->totalBuildCommittedGlobal, amount, "a build peak");
	LWLockRelease(header->lock);
}

uint64
SvsMemoryResidencyBudget(Oid dbOid)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	uint64		budget;

	LWLockAcquire(&entry->memLock, LW_SHARED);
	RequireAdmitted(entry, dbOid);
	budget = entry->residencyBudget;
	LWLockRelease(&entry->memLock);

	return budget;
}

void
SvsMemoryAdmitDatabase(Oid dbOid, uint64 residencyBudget, uint64 durableCommittedFloor)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	VamanaWorkerShmemHeader *header = VamanaWorkerHeader();
	uint64		projectedGlobalTotal;

	if (residencyBudget == 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("database %u cannot be admitted at a zero residency budget", dbOid),
				 errhint("A budget of 0 means \"not admitted\" everywhere else in this module; every admitted database needs a budget greater than zero.")));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	{
		uint64		realUsage = entry->residencyBytesCommitted + SumReclaimableBytes(entry);
		uint64		committedFloor = Max(realUsage, durableCommittedFloor);

		if (residencyBudget < committedFloor)
		{
			LWLockRelease(&entry->memLock);
			ereport(ERROR,
					(errcode(ERRCODE_OUT_OF_MEMORY),
					 errmsg("database %u's residency budget cannot be lowered below its already-committed bytes",
							dbOid),
					 errdetail("Requested %llu byte budget, %llu bytes already committed.",
							   (unsigned long long) residencyBudget,
							   (unsigned long long) committedFloor)));
		}
	}

	LWLockAcquire(header->lock, LW_EXCLUSIVE);

	projectedGlobalTotal = header->totalResidencyCommittedGlobal;
	SubtractFloored(&projectedGlobalTotal, entry->residencyBudget, "a database's prior residency budget");
	projectedGlobalTotal += residencyBudget;

	if (projectedGlobalTotal > ResidencyMemoryCeilingBytes())
	{
		LWLockRelease(header->lock);
		LWLockRelease(&entry->memLock);
		ereport(ERROR,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("admitting database %u at %llu bytes would exceed svs.max_residency_memory",
						dbOid, (unsigned long long) residencyBudget),
				 errdetail("Every admitted database's residency budget would sum to %llu bytes, over the %llu byte ceiling.",
						   (unsigned long long) projectedGlobalTotal,
						   (unsigned long long) ResidencyMemoryCeilingBytes())));
	}

	header->totalResidencyCommittedGlobal = projectedGlobalTotal;
	entry->residencyBudget = residencyBudget;

	LWLockRelease(header->lock);
	LWLockRelease(&entry->memLock);
}

/* No ceiling re-check here: already-committed bytes must never be stranded, even if that leaves the total over svs.max_residency_memory until the next admission. */
void
SvsMemoryRestoreResidencyBudget(Oid dbOid, uint64 priorBudget)
{
	VamanaWorkerShmem *entry = VamanaWorkerLookupSlot(dbOid);
	VamanaWorkerShmemHeader *header = VamanaWorkerHeader();
	uint64		restoredBudget;
	uint64		projectedGlobalTotal;

	if (entry == NULL)
		return;

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	restoredBudget = Max(priorBudget,
						  entry->residencyBytesCommitted + SumReclaimableBytes(entry));
	if (restoredBudget != priorBudget)
		ereport(WARNING,
				(errmsg("SVS memory accounting: database %u's residency budget restored to %llu bytes on transaction abort, not its pre-transaction %llu, to cover bytes already committed under the aborted value",
						dbOid,
						(unsigned long long) restoredBudget,
						(unsigned long long) priorBudget)));

	LWLockAcquire(header->lock, LW_EXCLUSIVE);

	projectedGlobalTotal = header->totalResidencyCommittedGlobal;
	SubtractFloored(&projectedGlobalTotal, entry->residencyBudget,
					 "a database's aborted residency budget change");
	header->totalResidencyCommittedGlobal = projectedGlobalTotal + restoredBudget;
	entry->residencyBudget = restoredBudget;

	LWLockRelease(header->lock);
	LWLockRelease(&entry->memLock);
}

void
SvsMemoryReserveBuild(Oid dbOid, Oid relid, uint64 buildPeak, uint64 residencyEstimate)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	SvsMemReservation *existing;
	SvsMemReservation *reservation;
	bool		isRebuild;
	uint64		priorResidentBytes = 0;
	uint64		residencyBaseline;
	bool		fits;

	Assert(OidIsValid(relid));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	RequireAdmitted(entry, dbOid);

	existing = FindReservation(entry, relid);
	isRebuild = existing != NULL && existing->state == SVS_MEM_RESIDENT;

	if (existing != NULL && !isRebuild)
	{
		LWLockRelease(&entry->memLock);
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("index %u in database %u already has an SVS memory reservation",
						relid, dbOid)));
	}

	/*
	 * A RESIDENT reservation for relid means a rebuild (REINDEX, or a
	 * worker-restart rebuild of an index whose reservation survived the
	 * restart), not a fresh build: the same relid's earlier load is still
	 * fully resident. Hold its prior bytes aside rather than folding them
	 * out of residencyBytesCommitted here, so the counter never understates
	 * what is genuinely resident for as long as the rebuild is in progress;
	 * a concurrent load elsewhere in the database can therefore consume the
	 * headroom this rebuild is counting on, and the rebuild then fails at
	 * confirm rather than here. That is the correct trade, since the
	 * alternative is a counter that understates live residency for the
	 * whole duration of a long rebuild.
	 */
	if (isRebuild)
	{
		residencyBaseline = entry->residencyBytesCommitted;
		priorResidentBytes = existing->measuredBytes;
		SubtractFloored(&residencyBaseline, priorResidentBytes,
						 "a rebuild's prior resident bytes");
	}
	else
		residencyBaseline = entry->residencyBytesCommitted;

	fits = residencyBaseline + residencyEstimate <= entry->residencyBudget;

	if (!fits)
	{
		uint64		budget = entry->residencyBudget;

		LWLockRelease(&entry->memLock);
		ereport(ERROR,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("build of index %u would exceed database %u's residency budget", relid, dbOid),
				 errdetail("Requested %llu bytes, %llu already committed, %llu byte budget.",
						   (unsigned long long) residencyEstimate,
						   (unsigned long long) residencyBaseline,
						   (unsigned long long) budget)));
	}

	/*
	 * Claim the reservation slot before touching any counter, so a full
	 * reservation table leaves every counter untouched. A rebuild reuses its
	 * existing slot instead of claiming a new one, so the table can never be
	 * full on that path.
	 */
	reservation = isRebuild ? existing : AllocateReservation(entry, relid, SVS_ALLOC_FOR_BUILD);

	if (!TryAddGlobalBuildCommitted(buildPeak))
	{
		if (!isRebuild)
			FreeReservation(reservation);
		LWLockRelease(&entry->memLock);
		ereport(ERROR,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("build of index %u would exceed svs.max_build_memory", relid),
				 errdetail("Requested %llu bytes against the %llu byte ceiling.",
						   (unsigned long long) buildPeak,
						   (unsigned long long) BuildMemoryCeilingBytes())));
	}

	entry->buildBytesCommitted += buildPeak;
	/* A rebuild's prior resident bytes stay committed; nothing new is added
	 * here for that case, only for a fresh build's estimate. */
	if (!isRebuild)
		entry->residencyBytesCommitted += residencyEstimate;

	reservation->ownerPid = MyProcPid;
	reservation->reservedAt = GetCurrentTimestamp();
	reservation->estimateBytes = residencyEstimate;
	reservation->measuredBytes = 0;
	reservation->buildPeakBytes = buildPeak;
	reservation->priorResidentBytes = priorResidentBytes;
	reservation->state = isRebuild ? SVS_MEM_REBUILDING : SVS_MEM_RESERVED;

	LWLockRelease(&entry->memLock);
}

/*
 * The build-peak margin is a calibrated 15%. buildPeak/6 is ~16.7%, the
 * smallest integer divisor whose margin does not fall below 15% (7 would
 * give only ~14.3%, undershooting the calibrated figure).
 */
#define SVS_BUILD_MEMORY_MARGIN_DIVISOR 6

/*
 * Per-backend baseline: PostgreSQL/SVS/MKL build-time working set that
 * SVSEstimateBuildMemory's residency breakdown does not account for and
 * that does not scale with rawBuffer, the only fixed-cost term in the
 * build-peak estimate. Scales with vector dimensionality, not
 * compression_type. Measured on the single growable vector buffer, priced
 * by allocated capacity: compression none, LeanVec and LVQ, both vector
 * and halfvec storage, row counts 10k/100k/500k, graph_degree 32/128,
 * tables freshly VACUUM ANALYZEd so buffer capacity matches the row count
 * exactly, at exactly the three dimensions below; see SvsDimBaselineBytes
 * for how an unmeasured dimension is charged. This term is an order of
 * magnitude larger than a fresh idle backend's own RSS, so it is real
 * SVS/MKL build-time working set, not per-backend connection overhead;
 * three measured dimensions cannot separate the two further. Each value is
 * the largest shortfall (measured peak RSS minus residency plus rawBuffer)
 * observed at that dimension, so the baseline alone is already an exact
 * upper bound (worst measured ratio 1.0000, before margin) with no
 * adjustment needed, and cannot under-predict at a dimension it measured.
 */
static const struct { int dims; double baseline_mb; } SvsDimBaselineTable[] = {
	{ 128,  107.03 },
	{ 768,  221.74 },
	{ 1536, 223.20 },
};

/*
 * Dimension-dependent adjustment to rawBuffer, shared by every
 * compression_type. At every measured dimension the baseline term alone
 * already upper-bounds every measured configuration, so this multiplier
 * is zero at all three points. Kept as a table, rather than removed, so a
 * future dimension whose shortfall genuinely grows with rawBuffer has
 * somewhere to record a nonzero value without changing the estimate's
 * shape.
 */
static const struct { int dims; double raw_multiplier; } SvsDimAdjustmentTable[] = {
	{ 128,  0.0 },			/* fitted <= 0, clamped to zero */
	{ 768,  0.0 },			/* fitted <= 0, clamped to zero */
	{ 1536, 0.0 },			/* fitted <= 0, clamped to zero */
};

/*
 * Only 128, 768 and 1536 dimensions were measured, and interpolation across
 * three points is not supported by the data: the true progression across
 * dimensions decelerates, and three points cannot distinguish a curve from
 * noise well enough to fit one safely. So an unmeasured dimension is
 * charged the maximum value in the table rather than the nearest neighbour
 * or an interpolated one, on every one of these tables independently.
 * That upper envelope is the only rule available from three points that
 * cannot under-predict at a dimension none of them measured; it is
 * conservative by construction, not by tuning, and it should be replaced by
 * real measurements at additional dimensions rather than by a fitted curve.
 */
static double
SvsDimBaselineBytes(int dimensions)
{
	double		maxMb = 0;

	for (int i = 0; i < lengthof(SvsDimBaselineTable); i++)
	{
		if (SvsDimBaselineTable[i].dims == dimensions)
			return SvsDimBaselineTable[i].baseline_mb * 1024 * 1024;
		maxMb = Max(maxMb, SvsDimBaselineTable[i].baseline_mb);
	}
	return maxMb * 1024 * 1024;
}

static double
SvsDimAdjustmentMultiplier(int dimensions)
{
	double		maxMultiplier = 0;

	for (int i = 0; i < lengthof(SvsDimAdjustmentTable); i++)
	{
		if (SvsDimAdjustmentTable[i].dims == dimensions)
			return SvsDimAdjustmentTable[i].raw_multiplier;
		maxMultiplier = Max(maxMultiplier, SvsDimAdjustmentTable[i].raw_multiplier);
	}
	return maxMultiplier;
}

/*
 * Adds a and b, raising an admission-time error naming relid rather than
 * silently wrapping, since every term downstream of this sum multiplies
 * numVectors by dimensions and a wrapped sum would under-predict the one
 * number this gate exists to get right.
 */
static uint64
SvsBuildPeakCheckedAdd(uint64 a, uint64 b, Oid relid)
{
	uint64		result;

	if (pg_add_u64_overflow(a, b, &result))
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("build memory estimate for index %u overflowed", relid)));
	return result;
}

#define LEANVEC_TRAINING_SAMPLE_ROWS	100000
#define SVD_DXD_MATRIX_COUNT			2
#define SAMPLE_COPIES_FEW_ROWS			3
#define SAMPLE_COPIES_MANY_ROWS			2

static Size
FloatMatrixBytes(uint64 rows, uint64 columns)
{
	return mul_size(mul_size(rows, columns), sizeof(float));
}

/* LAPACK's sgesvd changes path once columns are at least 1.6 (8/5) times rows */
static bool
SampleHasFarFewerRowsThanDimensions(uint64 sampleRows, uint64 dimensions)
{
	return sampleRows * 8 <= dimensions * 5;
}

uint64
SvsLeanVecTrainingPeakBytes(int64 numVectors, int dimensions)
{
	uint64		rows;
	uint64		dims;
	uint64		sampleRows;
	uint64		sampleCopies;
	Size		rawBufferBytes;
	Size		sampleCopiesBytes;
	Size		svdMatricesBytes;

	if (numVectors <= 0 || dimensions <= 0)
		return 0;

	rows = (uint64) numVectors;
	dims = (uint64) dimensions;
	sampleRows = Min(rows, LEANVEC_TRAINING_SAMPLE_ROWS);
	sampleCopies = SampleHasFarFewerRowsThanDimensions(sampleRows, dims) ?
		SAMPLE_COPIES_FEW_ROWS : SAMPLE_COPIES_MANY_ROWS;

	rawBufferBytes = FloatMatrixBytes(rows, dims);
	sampleCopiesBytes = mul_size(sampleCopies, FloatMatrixBytes(sampleRows, dims));
	svdMatricesBytes = mul_size(SVD_DXD_MATRIX_COUNT, FloatMatrixBytes(dims, dims));

	return add_size(add_size(rawBufferBytes, sampleCopiesBytes), svdMatricesBytes);
}

static uint64
BuildRawBufferBytes(const SvsBuildMemoryRequest *request)
{
	if (request->bufferCapacity > 0 &&
		(uint64) request->dimensions > UINT64_MAX / sizeof(float) / (uint64) request->bufferCapacity)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("vector dataset too large to index "
						"(" INT64_FORMAT " vectors x %d dimensions exceeds memory limit)",
						request->numVectors, request->dimensions)));

	return (uint64) request->bufferCapacity * request->dimensions * sizeof(float);
}

static uint64
BuildResidencyBytes(const SvsBuildMemoryRequest *request)
{
	uint64		residency;

	residency = SvsBuildPeakCheckedAdd(request->graphBytes, request->dataBytes,
									   request->relid);
	residency = SvsBuildPeakCheckedAdd(residency, request->metadataBytes,
									   request->relid);

	if (request->numVectors > 0 && residency == 0)
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("build memory estimate for index %u is implausible",
						request->relid),
				 errdetail("SVS reported a zero-byte estimate for a " INT64_FORMAT "-vector build.",
						   request->numVectors)));
	return residency;
}

static uint64
CalibratedBuildPeak(const SvsBuildMemoryRequest *request,
					const SvsBuildMemoryEstimate *estimate)
{
	uint64		peak;
	uint64		term;

	peak = SvsBuildPeakCheckedAdd(estimate->residency, estimate->rawBuffer, request->relid);
	peak = SvsBuildPeakCheckedAdd(peak,
								  (uint64) SvsDimBaselineBytes(request->dimensions),
								  request->relid);
	term = (uint64) ceil(SvsDimAdjustmentMultiplier(request->dimensions) *
						 (double) estimate->rawBuffer);
	return SvsBuildPeakCheckedAdd(peak, term, request->relid);
}

static uint64
AddCalibratedMargin(uint64 peak, Oid relid)
{
	return SvsBuildPeakCheckedAdd(peak, peak / SVS_BUILD_MEMORY_MARGIN_DIVISOR, relid);
}

static uint64
EstimateUncompressedPeak(const SvsBuildMemoryRequest *request,
						 SvsBuildMemoryEstimate *estimate)
{
	estimate->peakPhase = "calibrated";
	return AddCalibratedMargin(CalibratedBuildPeak(request, estimate), request->relid);
}

static uint64
EstimateLVQPeak(const SvsBuildMemoryRequest *request,
				SvsBuildMemoryEstimate *estimate)
{
	estimate->peakPhase = "calibrated";
	return AddCalibratedMargin(CalibratedBuildPeak(request, estimate), request->relid);
}

#define LEANVEC_MARGIN_DIVISOR					12
#define LEANVEC_MIN_MARGIN_BYTES				((uint64) 100 * 1024 * 1024)
#define LEANVEC_PROJECTION_MATRIX_COUNT			2
#define LEANVEC_ASSEMBLY_MATRIX_COUNT			3
#define LEANVEC_BATCH_ROWS_DIVISOR				10
#define LEANVEC_BATCH_MIN_ROWS					1000
#define LEANVEC_BATCH_MAX_ROWS					1000000
#define TRANSLATOR_MAP_COUNT					2
#define TRANSLATOR_MAP_BUCKET_BYTES				24
#define TRANSLATOR_MAP_BUCKETS_PER_ROW			2
#define END_OF_BUILD_BUFFER_MIN_DEGREE			4
#define END_OF_BUILD_BUFFER_BYTES_PER_DEGREE_NUM	((uint64) 61 * 1024 * 1024)
#define END_OF_BUILD_BUFFER_BYTES_PER_DEGREE_DEN	80

typedef struct LeanVecPhaseInput
{
	const SvsBuildMemoryRequest *request;
	uint64		rows;
	uint64		sampleRows;
	uint64		dims;
	uint64		reducedDims;
	Size		rawBuffer;
	Size		residency;
}			LeanVecPhaseInput;

static uint64
LeanVecReducedDims(const SvsBuildMemoryRequest *request)
{
	if (request->leanvecDims > 0)
		return (uint64) request->leanvecDims;
	return (uint64) Max(request->dimensions / 2, 1);
}

static Size
LeanVecProjectionBytes(const LeanVecPhaseInput *in)
{
	return mul_size(LEANVEC_PROJECTION_MATRIX_COUNT, FloatMatrixBytes(in->dims, in->reducedDims));
}

static uint64
LeanVecConversionBatchRows(uint64 rows)
{
	uint64		batchRows = rows / LEANVEC_BATCH_ROWS_DIVISOR;

	batchRows = Min(Max(batchRows, LEANVEC_BATCH_MIN_ROWS), LEANVEC_BATCH_MAX_ROWS);
	return Min(rows, batchRows);
}

static uint64
LeanVecReducedRowsPerBlock(uint64 blockBytes, uint64 reducedDims)
{
	uint64		rows = blockBytes / FloatMatrixBytes(1, reducedDims);

	return rows == 0 ? 1 : pg_prevpower2_64(rows);
}

static Size
TranslatorMapsBytes(uint64 rows)
{
	if (rows == 0)
		return 0;
	return mul_size(mul_size(TRANSLATOR_MAP_COUNT, TRANSLATOR_MAP_BUCKET_BYTES),
					pg_nextpower2_64(mul_size(TRANSLATOR_MAP_BUCKETS_PER_ROW, rows)));
}

static Size
EndOfBuildBufferBytes(int graphDegree)
{
	uint64		degrees = (uint64) Max(graphDegree - END_OF_BUILD_BUFFER_MIN_DEGREE, 0);

	return mul_size(degrees, END_OF_BUILD_BUFFER_BYTES_PER_DEGREE_NUM) /
		END_OF_BUILD_BUFFER_BYTES_PER_DEGREE_DEN;
}

static Size
LeanVecMatrixExtractionPhase(const LeanVecPhaseInput *in)
{
	Size		size = in->rawBuffer;

	size = add_size(size, FloatMatrixBytes(in->sampleRows, in->dims));
	size = add_size(size, FloatMatrixBytes(in->dims, in->dims));
	return add_size(size, FloatMatrixBytes(in->dims, in->reducedDims));
}

static Size
LeanVecMatrixAssemblyPhase(const LeanVecPhaseInput *in)
{
	return add_size(in->rawBuffer,
					mul_size(LEANVEC_ASSEMBLY_MATRIX_COUNT,
							 FloatMatrixBytes(in->dims, in->reducedDims)));
}

static Size
LeanVecReducedCopyBytes(const LeanVecPhaseInput *in)
{
	uint64		rowsPerBlock = LeanVecReducedRowsPerBlock(in->request->blockBytes,
														  in->reducedDims);
	uint64		blocks = in->rows / rowsPerBlock + (in->rows % rowsPerBlock != 0);

	return FloatMatrixBytes(mul_size(blocks, rowsPerBlock), in->reducedDims);
}

static Size
LeanVecConversionPhase(const LeanVecPhaseInput *in)
{
	uint64		batchRows = LeanVecConversionBatchRows(in->rows);
	Size		size = add_size(in->rawBuffer, LeanVecProjectionBytes(in));

	size = add_size(size, LeanVecReducedCopyBytes(in));
	return add_size(size, FloatMatrixBytes(batchRows, add_size(in->dims, in->reducedDims)));
}

static Size
LeanVecPreGraphPhase(const LeanVecPhaseInput *in)
{
	Size		size = add_size(in->rawBuffer, LeanVecProjectionBytes(in));

	size = add_size(size, in->request->dataBytes);
	return add_size(size, LeanVecReducedCopyBytes(in));
}

static Size
LeanVecGraphBuildPhase(const LeanVecPhaseInput *in)
{
	return add_size(add_size(in->rawBuffer, LeanVecProjectionBytes(in)), in->residency);
}

static Size
LeanVecPostBuildPhase(const LeanVecPhaseInput *in)
{
	Size		size = add_size(in->rawBuffer, LeanVecProjectionBytes(in));

	size = add_size(size, in->request->dataBytes);
	size = add_size(size, in->request->graphBytes);
	size = add_size(size, TranslatorMapsBytes(in->rows));
	return add_size(size, EndOfBuildBufferBytes(in->request->graphDegree));
}

static uint64
AddLeanVecMargin(uint64 peak, Oid relid)
{
	return SvsBuildPeakCheckedAdd(peak,
								  Max(peak / LEANVEC_MARGIN_DIVISOR, LEANVEC_MIN_MARGIN_BYTES),
								  relid);
}

static uint64
EstimateLeanVecPeak(const SvsBuildMemoryRequest *request,
					SvsBuildMemoryEstimate *estimate)
{
	uint64		rows = (uint64) Max(request->numVectors, 0);
	LeanVecPhaseInput in = {
		.request = request,
		.rows = rows,
		.sampleRows = Min(rows, LEANVEC_TRAINING_SAMPLE_ROWS),
		.dims = (uint64) request->dimensions,
		.reducedDims = LeanVecReducedDims(request),
		.rawBuffer = estimate->rawBuffer,
		.residency = estimate->residency,
	};
	const struct
	{
		const char *name;
		uint64		bytes;
	}			phases[] = {
		{"training", SvsLeanVecTrainingPeakBytes(request->numVectors, request->dimensions)},
		{"matrix extraction", LeanVecMatrixExtractionPhase(&in)},
		{"matrix assembly", LeanVecMatrixAssemblyPhase(&in)},
		{"conversion", LeanVecConversionPhase(&in)},
		{"pre-graph", LeanVecPreGraphPhase(&in)},
		{"graph build", LeanVecGraphBuildPhase(&in)},
		{"post build", LeanVecPostBuildPhase(&in)},
	};
	uint64		peak = 0;

	estimate->trainingPeak = phases[0].bytes;
	for (int i = 0; i < lengthof(phases); i++)
	{
		if (phases[i].bytes > peak)
		{
			peak = phases[i].bytes;
			estimate->peakPhase = phases[i].name;
		}
	}
	return AddLeanVecMargin(peak, request->relid);
}

SvsBuildMemoryEstimate
SvsMemoryEstimateBuild(const SvsBuildMemoryRequest *request)
{
	SvsBuildMemoryEstimate estimate = {0};

	estimate.rawBuffer = BuildRawBufferBytes(request);
	estimate.residency = BuildResidencyBytes(request);

	switch (request->compression)
	{
		case SVS_BUILD_COMPRESSION_NONE:
			estimate.buildPeak = EstimateUncompressedPeak(request, &estimate);
			return estimate;
		case SVS_BUILD_COMPRESSION_LVQ:
			estimate.buildPeak = EstimateLVQPeak(request, &estimate);
			return estimate;
		case SVS_BUILD_COMPRESSION_LEANVEC:
			estimate.buildPeak = EstimateLeanVecPeak(request, &estimate);
			return estimate;
	}

	elog(ERROR, "unrecognized build compression: %d", (int) request->compression);
	pg_unreachable();
}

uint64
SvsMemoryAdmitBuild(const SvsBuildMemoryRequest *request)
{
	SvsBuildMemoryEstimate estimate = SvsMemoryEstimateBuild(request);

	ereport(DEBUG1,
			(errmsg("build memory estimate for index %u", request->relid),
			 errdetail_log("graphBytes " UINT64_FORMAT ", dataBytes " UINT64_FORMAT
						   ", metadataBytes " UINT64_FORMAT
						   "; residency " UINT64_FORMAT ", rawBuffer " UINT64_FORMAT
						   ", trainingPeak " UINT64_FORMAT ", blockBytes " UINT64_FORMAT
						   "; peak phase %s, buildPeak (margined) " UINT64_FORMAT " bytes.",
						   request->graphBytes, request->dataBytes, request->metadataBytes,
						   estimate.residency, estimate.rawBuffer,
						   estimate.trainingPeak, request->blockBytes,
						   estimate.peakPhase, estimate.buildPeak)));

	SvsMemoryReserveBuild(MyDatabaseId, request->relid, estimate.buildPeak, estimate.residency);
	return estimate.buildPeak;
}

void
SvsMemoryCheckEstimatedBuildSize(double reltuples, int dimensions)
{
	uint64		estimatedBytes;

	if (reltuples <= 0)
		return;

	estimatedBytes = (uint64) reltuples * (uint64) dimensions * sizeof(float);

	if (estimatedBytes > BuildMemoryCeilingBytes())
		ereport(ERROR,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("estimated build size exceeds svs.max_build_memory"),
				 errdetail("Estimated %.0f rows x %d dimensions ~= %llu bytes against the %llu byte ceiling.",
						   reltuples, dimensions,
						   (unsigned long long) estimatedBytes,
						   (unsigned long long) BuildMemoryCeilingBytes())));
}

void
SvsMemoryCheckGrowthSize(uint64 requestedBytes)
{
	if (requestedBytes > BuildMemoryCeilingBytes())
		ereport(ERROR,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("build buffer growth exceeds svs.max_build_memory"),
				 errdetail("Requested %llu bytes against the %llu byte ceiling.",
						   (unsigned long long) requestedBytes,
						   (unsigned long long) BuildMemoryCeilingBytes())));
}

bool
SvsMemoryConfirmBuild(Oid dbOid, Oid relid, uint64 buildPeak, uint64 measuredResidencyBytes)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	SvsMemReservation *reservation;
	uint64		residencyWithoutPrior;
	uint64		priorContribution;
	bool		isRebuild;
	bool		fits;

	Assert(OidIsValid(relid));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	reservation = FindReservation(entry, relid);
	if (reservation == NULL)
	{
		LWLockRelease(&entry->memLock);
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("no pending build reservation for index %u in database %u", relid, dbOid)));
	}

	/*
	 * A reservation can only be pending confirmation in RESERVED (a fresh
	 * build) or REBUILDING (a rebuild). Any other state means something
	 * else already finished it -- most notably, ReconcileLoad's own
	 * independent load can claim a REBUILDING record straight to RESIDENT
	 * ahead of this call. Confirming against that record would fold out
	 * its stale estimateBytes instead of its real committed measuredBytes,
	 * and stamp it CONFIRMED with no owner. Error instead of guessing.
	 */
	if (reservation->state != SVS_MEM_RESERVED && reservation->state != SVS_MEM_REBUILDING)
	{
		LWLockRelease(&entry->memLock);
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("build reservation for index %u in database %u is not pending confirmation",
						relid, dbOid)));
	}

	isRebuild = reservation->state == SVS_MEM_REBUILDING;

	SubtractFloored(&entry->buildBytesCommitted, buildPeak, "a build peak");
	SubtractGlobalBuildCommitted(buildPeak);

	/* The build peak above is now released; the reaper must not release it again. */
	reservation->buildPeakBytes = 0;

	/*
	 * A fresh build's committed bytes include its estimate, added by
	 * ReserveBuild; a rebuild's committed bytes never got its estimate
	 * added at all and instead still hold its prior resident measurement,
	 * left there by ReserveBuild on purpose. Either way, this is the
	 * contribution to fold out before testing the newly measured size.
	 */
	priorContribution = isRebuild ? reservation->priorResidentBytes : reservation->estimateBytes;

	residencyWithoutPrior = entry->residencyBytesCommitted;
	SubtractFloored(&residencyWithoutPrior, priorContribution, "a build handoff's prior residency contribution");
	fits = residencyWithoutPrior + measuredResidencyBytes <= entry->residencyBudget;

	if (fits)
	{
		entry->residencyBytesCommitted = residencyWithoutPrior + measuredResidencyBytes;
		reservation->state = SVS_MEM_CONFIRMED;
		reservation->measuredBytes = measuredResidencyBytes;
		reservation->priorResidentBytes = 0;

		/*
		 * A freshly confirmed build or rebuild is a newly measured graph
		 * with no aborted-insert history of its own; any debt the old
		 * graph was carrying (isRebuild) does not apply to it.
		 */
		reservation->reclaimableBytes = 0;
		reservation->residentGeneration = ++entry->nextResidentGeneration;
	}
	else if (isRebuild)
	{
		/*
		 * The old graph is still fully resident and on disk; the failed
		 * rebuild attempt must not strip its accounting, only give up its
		 * own new estimate.
		 */
		RestorePriorResidency(entry, reservation);
	}
	else
	{
		entry->residencyBytesCommitted = residencyWithoutPrior;
		FreeReservation(reservation);
	}

	LWLockRelease(&entry->memLock);

	return fits;
}

void
SvsMemoryHandoffBuild(Oid dbOid, Oid relid)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	SvsMemReservation *reservation;

	Assert(OidIsValid(relid));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	reservation = FindReservation(entry, relid);
	if (reservation == NULL)
	{
		LWLockRelease(&entry->memLock);
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("no confirmed build reservation for index %u in database %u", relid, dbOid)));
	}

	if (reservation->state != SVS_MEM_CONFIRMED)
	{
		LWLockRelease(&entry->memLock);
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("build reservation for index %u in database %u is not confirmed, cannot hand off", relid, dbOid)));
	}
	reservation->state = SVS_MEM_HANDOFF;

	LWLockRelease(&entry->memLock);
}

void
SvsMemoryAbortBuild(Oid dbOid, Oid relid)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	SvsMemReservation *reservation;

	Assert(OidIsValid(relid));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	reservation = FindReservation(entry, relid);

	/*
	 * A RESIDENT reservation already belongs to the database, handed off by
	 * SvsMemoryReconcileLoad; only SvsMemoryAccountUnload may release it.
	 * This function is reached in that state when a synchronous warm-up
	 * load succeeds and a later statement in the same build transaction
	 * still fails, so leave the reservation exactly as it is.
	 */
	if (reservation != NULL && reservation->state != SVS_MEM_RESIDENT)
	{
		/*
		 * CREATE INDEX's relation lock keeps any other backend out of
		 * RESERVED/CONFIRMED/HANDOFF/REBUILDING for this relid, so only the
		 * reserving backend can ever reach this branch for it.
		 */
		Assert(reservation->ownerPid == MyProcPid);

		if (reservation->buildPeakBytes > 0)
		{
			SubtractFloored(&entry->buildBytesCommitted, reservation->buildPeakBytes,
							 "a build peak");
			SubtractGlobalBuildCommitted(reservation->buildPeakBytes);
		}

		if (reservation->state == SVS_MEM_REBUILDING)
		{
			/*
			 * The old graph is still fully resident and on disk; an
			 * aborted rebuild must give back only its own new estimate,
			 * never the bytes the database already held before it started.
			 */
			RestorePriorResidency(entry, reservation);
		}
		else
		{
			uint64		residencyHeld = (reservation->state == SVS_MEM_RESERVED) ?
				reservation->estimateBytes : reservation->measuredBytes;

			SubtractFloored(&entry->residencyBytesCommitted, residencyHeld,
							 "an aborted build's residency reservation");
			FreeReservation(reservation);
		}
	}

	LWLockRelease(&entry->memLock);
}

bool
SvsMemoryReconcileLoad(Oid dbOid, Oid relid, uint64 measuredBytes, uint64 capacityHeadroomVectors)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	SvsMemReservation *reservation;
	bool		fits;

	Assert(OidIsValid(relid));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	RequireAdmitted(entry, dbOid);

	reservation = FindReservation(entry, relid);
	if (reservation != NULL)
	{
		uint64		priorContribution;
		uint64		residencyWithoutPrior;

		/*
		 * RESERVED's committed contribution is its estimate; REBUILDING's is
		 * priorResidentBytes, since ReserveBuild never adds a rebuild's
		 * estimate to residencyBytesCommitted at all; every other state's is
		 * its measured size.
		 */
		if (reservation->state == SVS_MEM_RESERVED)
			priorContribution = reservation->estimateBytes;
		else if (reservation->state == SVS_MEM_REBUILDING)
			priorContribution = reservation->priorResidentBytes;
		else
			priorContribution = reservation->measuredBytes;

		residencyWithoutPrior = entry->residencyBytesCommitted;

		SubtractFloored(&residencyWithoutPrior, priorContribution,
						 "a load reconcile's prior contribution");
		fits = residencyWithoutPrior + measuredBytes <= entry->residencyBudget;

		if (fits)
		{
			/*
			 * A REBUILDING record reaching here ahead of its own Confirm
			 * still owes the RESIDENT convention: no outstanding build peak,
			 * no leftover prior-residency figure.
			 */
			if (reservation->state == SVS_MEM_REBUILDING && reservation->buildPeakBytes > 0)
			{
				SubtractFloored(&entry->buildBytesCommitted, reservation->buildPeakBytes,
								 "a build peak");
				SubtractGlobalBuildCommitted(reservation->buildPeakBytes);
			}

			entry->residencyBytesCommitted = residencyWithoutPrior + measuredBytes;
			reservation->state = SVS_MEM_RESIDENT;
			reservation->ownerPid = 0;
			reservation->measuredBytes = measuredBytes;
			reservation->capacityHeadroomVectors = capacityHeadroomVectors;
			reservation->priorResidentBytes = 0;
			reservation->buildPeakBytes = 0;

			/* A freshly loaded graph starts with no aborted-insert debt. */
			reservation->reclaimableBytes = 0;
			reservation->residentGeneration = ++entry->nextResidentGeneration;
		}
	}
	else
	{
		fits = entry->residencyBytesCommitted + measuredBytes <= entry->residencyBudget;

		if (fits)
		{
			reservation = AllocateReservation(entry, relid, SVS_ALLOC_FOR_LOAD);
			reservation->state = SVS_MEM_RESIDENT;
			reservation->ownerPid = 0;
			reservation->reservedAt = GetCurrentTimestamp();
			reservation->estimateBytes = measuredBytes;
			reservation->measuredBytes = measuredBytes;
			reservation->capacityHeadroomVectors = capacityHeadroomVectors;
			reservation->residentGeneration = ++entry->nextResidentGeneration;

			entry->residencyBytesCommitted += measuredBytes;
		}
	}

	LWLockRelease(&entry->memLock);

	return fits;
}

void
SvsMemoryAccountUnload(Oid dbOid, Oid relid)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	SvsMemReservation *reservation;
	uint64		residencyHeld;

	Assert(OidIsValid(relid));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	reservation = FindReservation(entry, relid);
	if (reservation == NULL)
	{
		LWLockRelease(&entry->memLock);
		ereport(WARNING,
				(errmsg("SVS memory accounting: unload of index %u in database %u has no reservation to release",
						relid, dbOid)));
		return;
	}

	/*
	 * A REBUILDING record's committed contribution is priorResidentBytes,
	 * not measuredBytes -- measuredBytes stays 0 until a rebuild confirms.
	 * Its build peak, otherwise only released by
	 * ConfirmBuild/AbortBuild/the reaper, must be released here too, since
	 * dropping the index takes the in-flight rebuild down with it.
	 */
	if (reservation->state == SVS_MEM_REBUILDING)
	{
		residencyHeld = reservation->priorResidentBytes;
		if (reservation->buildPeakBytes > 0)
		{
			SubtractFloored(&entry->buildBytesCommitted, reservation->buildPeakBytes,
							 "a build peak");
			SubtractGlobalBuildCommitted(reservation->buildPeakBytes);
		}
	}
	else
		residencyHeld = reservation->measuredBytes;

	SubtractFloored(&entry->residencyBytesCommitted, residencyHeld,
					"an unloaded index's residency");
	FreeReservation(reservation);

	LWLockRelease(&entry->memLock);
}

bool
SvsMemoryReserveInsert(Oid dbOid, Oid relid, uint64 deltaBytes)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	SvsMemReservation *resident;
	SvsMemInsertReservation *reservation;
	bool		consumesHeadroom;
	uint64		chargeBytes;
	bool		fits;

	Assert(OidIsValid(relid));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	RequireAdmitted(entry, dbOid);

	resident = FindReservation(entry, relid);
	consumesHeadroom = resident != NULL && resident->capacityHeadroomVectors > 0;
	chargeBytes = consumesHeadroom ? 0 : deltaBytes;

	fits = entry->residencyBytesCommitted + chargeBytes <= entry->residencyBudget;
	if (fits)
	{
		reservation = FindFreeInsertReservation(entry);
		if (reservation == NULL)
		{
			LWLockRelease(&entry->memLock);
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("too many concurrently pending SVS insert batches for database %u", dbOid),
					 errdetail("SVS_MAX_PENDING_INSERT_RESERVATIONS (%d) reservation slots are all in use.",
							   SVS_MAX_PENDING_INSERT_RESERVATIONS)));
		}

		reservation->relid = relid;
		reservation->ownerPid = MyProcPid;
		reservation->reservedAt = GetCurrentTimestamp();
		reservation->deltaBytes = chargeBytes;
		reservation->consumedHeadroom = consumesHeadroom;

		entry->residencyBytesCommitted += chargeBytes;
		if (consumesHeadroom)
			resident->capacityHeadroomVectors--;
	}

	LWLockRelease(&entry->memLock);

	return fits;
}

static SvsMemReservation *
FindResidentReservationOrError(VamanaWorkerShmem *entry, Oid dbOid, Oid relid,
								const char *action)
{
	SvsMemReservation *reservation = FindReservation(entry, relid);

	if (reservation == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("no resident reservation for index %u in database %u to %s",
						relid, dbOid, action)));

	return reservation;
}

static void
WarnIfResidencyOverBudget(VamanaWorkerShmem *entry, Oid dbOid, Oid relid, const char *afterWhat)
{
	if (entry->residencyBytesCommitted > entry->residencyBudget)
		ereport(WARNING,
				(errmsg("database %u's residency budget is now exceeded after %s index %u",
						dbOid, afterWhat, relid),
				 errdetail("%llu bytes committed, %llu byte budget.",
						   (unsigned long long) entry->residencyBytesCommitted,
						   (unsigned long long) entry->residencyBudget)));
}

void
SvsMemoryReanchorInsert(Oid dbOid, Oid relid, uint64 measuredBytes,
						 uint64 *growthBytesOut, uint32 *generationOut)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	SvsMemReservation *reservation;
	uint64		oldRaw;
	uint64		growth;
	uint64		newNet;

	Assert(OidIsValid(relid));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	reservation = FindResidentReservationOrError(entry, dbOid, relid, "reanchor");

	/*
	 * oldRaw is the last raw measurement this reservation stood for (net
	 * figure plus whatever was already reclaimable); growth is however much
	 * larger the fresh raw measurement is than that. A delete-driven drop
	 * (SVS frees only a little before compaction, but not never) clamps the
	 * debt down to the new raw total rather than going negative; it never
	 * grows the debt here -- only SvsMemoryCreditAbortedInserts does that.
	 */
	oldRaw = reservation->measuredBytes + reservation->reclaimableBytes;
	growth = (measuredBytes > oldRaw) ? (measuredBytes - oldRaw) : 0;

	if (measuredBytes < reservation->reclaimableBytes)
		reservation->reclaimableBytes = measuredBytes;

	newNet = measuredBytes - reservation->reclaimableBytes;

	SubtractFloored(&entry->residencyBytesCommitted, reservation->measuredBytes,
					"an index's pre-reanchor residency");
	ReleaseOldestInsertReservation(entry, relid);
	entry->residencyBytesCommitted += newNet;
	reservation->measuredBytes = newNet;

	Assert(reservation->measuredBytes + reservation->reclaimableBytes == measuredBytes);

	WarnIfResidencyOverBudget(entry, dbOid, relid, "an insert into");

	if (growthBytesOut != NULL)
		*growthBytesOut = growth;
	if (generationOut != NULL)
		*generationOut = reservation->residentGeneration;

	LWLockRelease(&entry->memLock);
}

void
SvsMemoryReconcileResident(Oid dbOid, Oid relid, uint64 measuredBytes,
						   uint64 *capacityHeadroomVectors)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	SvsMemReservation *reservation;

	Assert(OidIsValid(relid));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	reservation = FindResidentReservationOrError(entry, dbOid, relid, "reconcile");
	if (reservation->state != SVS_MEM_RESIDENT)
	{
		LWLockRelease(&entry->memLock);
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("reservation for index %u in database %u is not resident, cannot reconcile",
						relid, dbOid)));
	}

	SubtractFloored(&entry->residencyBytesCommitted, reservation->measuredBytes,
					"an index's pre-reconcile residency");
	entry->residencyBytesCommitted += measuredBytes;
	reservation->measuredBytes = measuredBytes;
	if (capacityHeadroomVectors != NULL)
		reservation->capacityHeadroomVectors = *capacityHeadroomVectors;

	/*
	 * measuredBytes here is always a post-compaction raw measurement (see
	 * the contract on this function in svs_memory.h): every byte SVS still
	 * holds is counted above, net, so nothing is left to call reclaimable.
	 */
	reservation->reclaimableBytes = 0;

	WarnIfResidencyOverBudget(entry, dbOid, relid, "a compact of");

	LWLockRelease(&entry->memLock);
}

/*
 * Closes out the pending insert reservation vamanainsert() opened for relid,
 * once its bytes are already accounted for under a reservation created by
 * SvsMemoryReconcileLoad rather than an existing one, as SvsMemoryReanchorInsert
 * assumes.
 */
void
SvsMemoryCloseInsertReservation(Oid dbOid, Oid relid)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);

	Assert(OidIsValid(relid));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);
	ReleaseOldestInsertReservation(entry, relid);
	LWLockRelease(&entry->memLock);
}

void
SvsMemoryAbortInsert(Oid dbOid, Oid relid)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	SvsMemInsertReservation *reservation;

	Assert(OidIsValid(relid));

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	reservation = FindInsertReservationByOwner(entry, relid, MyProcPid);
	if (reservation != NULL)
	{
		SubtractFloored(&entry->residencyBytesCommitted, reservation->deltaBytes,
						"an aborted pending insert reservation");
		if (reservation->consumedHeadroom)
		{
			SvsMemReservation *resident = FindReservation(entry, relid);

			if (resident != NULL)
				resident->capacityHeadroomVectors++;
		}
		FreeInsertReservation(reservation);
	}

	LWLockRelease(&entry->memLock);
}

bool
SvsMemoryCreditAbortedInserts(Oid dbOid, Oid relid, uint32 generation, uint64 growthBytes)
{
	VamanaWorkerShmem *entry = VamanaWorkerLookupSlot(dbOid);
	SvsMemReservation *reservation;
	bool		overCap = false;

	Assert(OidIsValid(relid));

	if (entry == NULL)
		return false;

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	reservation = FindReservation(entry, relid);

	if (reservation != NULL &&
		reservation->state == SVS_MEM_RESIDENT &&
		reservation->residentGeneration == generation &&
		vamana_compact_threshold_pct < 100)
	{
		uint64		credit = Min(growthBytes, reservation->measuredBytes);
		uint64		cap;

		SubtractFloored(&entry->residencyBytesCommitted, credit,
						 "an aborted insert's credited growth");
		SubtractFloored(&reservation->measuredBytes, credit,
						 "an aborted insert's reservation contribution");
		reservation->reclaimableBytes += credit;

		cap = (entry->residencyBudget * (uint64) vamana_compact_threshold_pct) / 100;
		overCap = SumReclaimableBytes(entry) > cap;
	}

	LWLockRelease(&entry->memLock);

	return overCap;
}

/*
 * A live PID can belong to a recycled process, not the original owner --
 * cross-check reservedAt against the current occupant's start time. An
 * unreadable start time counts as alive: a false "dead" verdict double-frees
 * bytes still in use, worse than leaving a live reservation one more cycle.
 */
static bool
OwnerPidIsDead(int ownerPid, TimestampTz reservedAt)
{
	PGPROC	   *proc;
	PgBackendStatus *beentry;

	if (ownerPid == 0)
		return false;

	proc = BackendPidGetProc(ownerPid);
	if (proc == NULL)
		return true;

	beentry = pgstat_get_beentry_by_proc_number(GetNumberFromPGProc(proc));
	if (beentry == NULL)
		return false;

	return beentry->st_proc_start_timestamp > reservedAt;
}

/*
 * Reclaims only RESERVED and REBUILDING reservations -- a build, or a
 * rebuild, a backend started but never finished. CONFIRMED, HANDOFF, and
 * RESIDENT all mean the build (or rebuild) succeeded; a dead owner there is
 * never an abandoned build, since every path off of CONFIRMED already
 * releases it elsewhere: a clean error unwinds through SvsMemoryAbortBuild
 * before commit, and a backend crash forces a full postmaster restart that
 * wipes this shared memory outright. Reaping CONFIRMED or HANDOFF would
 * instead delete a committed, on-disk index's reservation the moment its
 * building backend's ordinary post-commit disconnect makes that stale PID
 * look dead.
 *
 * For a RESERVED record, buildPeakBytes is always still outstanding --
 * only ConfirmBuild/AbortBuild ever zero it -- so it is released here too,
 * against both the per-database and the global build counters. Without
 * this second release, a backend that crashes between ReserveBuild and
 * ConfirmBuild would leak its build peak against svs.max_build_memory
 * forever, since neither the crashed backend nor anything else ever calls
 * SvsMemoryAbortBuild for it.
 *
 * A REBUILDING record's buildPeakBytes is released the same way, but its
 * residency bytes are not touched at all: ReserveBuild never added anything
 * to residencyBytesCommitted for a rebuild, so there is nothing to give
 * back. RestorePriorResidency instead just returns the reservation to
 * RESIDENT at its pre-rebuild measured size, the same restoration a live
 * backend's own AbortBuild would have performed; a dead owner mid-rebuild
 * must leave the old, still-resident graph's bytes correctly committed, not
 * leaked and not deleted.
 */
static void
ReapEntryReservations(VamanaWorkerShmem *entry)
{
	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	for (int i = 0; i < VAMANA_MAX_INDEXES; i++)
	{
		SvsMemReservation *reservation = &entry->reservations[i];

		if (reservation->relid == InvalidOid)
			continue;
		if (reservation->state != SVS_MEM_RESERVED &&
			reservation->state != SVS_MEM_REBUILDING)
			continue;
		if (!OwnerPidIsDead(reservation->ownerPid, reservation->reservedAt))
			continue;

		if (reservation->buildPeakBytes > 0)
		{
			SubtractFloored(&entry->buildBytesCommitted, reservation->buildPeakBytes,
							 "a dead backend's build peak");
			SubtractGlobalBuildCommitted(reservation->buildPeakBytes);
		}

		if (reservation->state == SVS_MEM_REBUILDING)
			RestorePriorResidency(entry, reservation);
		else
		{
			SubtractFloored(&entry->residencyBytesCommitted, reservation->estimateBytes,
							 "a dead backend's build reservation");
			FreeReservation(reservation);
		}
	}

	for (int i = 0; i < SVS_MAX_PENDING_INSERT_RESERVATIONS; i++)
	{
		SvsMemInsertReservation *reservation = &entry->insertReservations[i];

		if (reservation->relid == InvalidOid)
			continue;
		if (!OwnerPidIsDead(reservation->ownerPid, reservation->reservedAt))
			continue;

		SubtractFloored(&entry->residencyBytesCommitted, reservation->deltaBytes,
						 "a dead backend's pending insert reservation");
		FreeInsertReservation(reservation);
	}

	LWLockRelease(&entry->memLock);
}

static bool
OidInArray(Oid relid, const Oid *array, int count)
{
	for (int i = 0; i < count; i++)
		if (array[i] == relid)
			return true;
	return false;
}

void
SvsMemoryReconcileResidentReservations(Oid dbOid, const Oid *liveRelids, int numLiveRelids,
										Oid *droppedRelids, int *numDropped)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);

	*numDropped = 0;

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	for (int i = 0; i < VAMANA_MAX_INDEXES; i++)
	{
		SvsMemReservation *reservation = &entry->reservations[i];

		if (reservation->relid == InvalidOid)
			continue;
		if (reservation->state != SVS_MEM_RESIDENT)
			continue;
		if (OidInArray(reservation->relid, liveRelids, numLiveRelids))
			continue;

		SubtractFloored(&entry->residencyBytesCommitted, reservation->measuredBytes,
						 "a dropped index's stale resident reservation");
		droppedRelids[(*numDropped)++] = reservation->relid;
		FreeReservation(reservation);
	}

	LWLockRelease(&entry->memLock);
}

void
SvsMemorySeedDurableResidency(Oid dbOid, Oid relid, uint64 durableBytes)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	bool		alreadyReserved;

	LWLockAcquire(&entry->memLock, LW_SHARED);
	alreadyReserved = FindReservation(entry, relid) != NULL;
	LWLockRelease(&entry->memLock);

	if (alreadyReserved)
		return;

	if (!SvsMemoryReconcileLoad(dbOid, relid, durableBytes, 0))
		ereport(WARNING,
				(errmsg("vamana worker: durable residency seed for index %u exceeds this database's residency budget",
						relid),
				 errdetail("Durable size %llu bytes.", (unsigned long long) durableBytes)));
}

/*
 * Snapshots which databases currently hold a slot under one LW_SHARED pass
 * over the header, then processes each separately so memLock is always
 * acquired without the header lock already held -- the reverse of that
 * would invert the mandated "memLock before the header lock" order, since
 * ReapEntryReservations itself takes the header lock whenever it releases a
 * dead build peak.
 */
void
SvsMemoryReapDeadReservations(void)
{
	VamanaWorkerShmemHeader *header = VamanaWorkerHeader();
	int			numSlots = VamanaWorkerSlotCapacity();
	Oid		   *reservedDbOids = palloc(sizeof(Oid) * numSlots);
	int			numReserved = 0;

	LWLockAcquire(header->lock, LW_SHARED);
	for (int i = 0; i < numSlots; i++)
		if (OidIsValid(header->slots[i].dbOid))
			reservedDbOids[numReserved++] = header->slots[i].dbOid;
	LWLockRelease(header->lock);

	for (int i = 0; i < numReserved; i++)
	{
		VamanaWorkerShmem *entry = VamanaWorkerLookupSlot(reservedDbOids[i]);

		if (entry != NULL)
			ReapEntryReservations(entry);
	}

	pfree(reservedDbOids);
}

bool
SvsMemoryReadStats(Oid dbOid, SvsMemoryStats *out)
{
	VamanaWorkerShmem *entry = VamanaWorkerLookupSlot(dbOid);

	if (entry == NULL)
		return false;

	LWLockAcquire(&entry->memLock, LW_SHARED);

	if (entry->residencyBudget == 0)
	{
		LWLockRelease(&entry->memLock);
		return false;
	}

	out->residencyBudget = entry->residencyBudget;
	out->residencyBytesCommitted = entry->residencyBytesCommitted;
	out->buildBytesCommitted = entry->buildBytesCommitted;
	out->residencyBytesReclaimable = SumReclaimableBytes(entry);

	LWLockRelease(&entry->memLock);

	return true;
}

uint64
SvsMemorySearchScratchBytesPerQuery(Oid dbOid, Oid relid)
{
	VamanaWorkerShmem *entry = VamanaWorkerLookupSlot(dbOid);
	SvsMemReservation *reservation;
	uint64		bytesPerQuery = 0;

	Assert(OidIsValid(relid));

	if (entry == NULL)
		return 0;

	LWLockAcquire(&entry->memLock, LW_SHARED);

	reservation = FindReservation(entry, relid);
	if (reservation != NULL)
		bytesPerQuery = reservation->searchScratchBytesPerQuery;

	LWLockRelease(&entry->memLock);

	return bytesPerQuery;
}

void
SvsMemoryRecheckSearchScratchOptions(Oid dbOid, Oid relid, int searchWindowSize,
									  bool useSearchHistory)
{
	VamanaWorkerShmem *entry = VamanaWorkerLookupSlot(dbOid);
	SvsMemReservation *reservation;

	Assert(OidIsValid(relid));

	if (entry == NULL)
		return;

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	reservation = FindReservation(entry, relid);
	if (reservation != NULL)
	{
		if (reservation->cachedSearchWindowSize != searchWindowSize ||
			reservation->cachedUseSearchHistory != useSearchHistory)
			reservation->searchScratchBytesPerQuery = 0;

		reservation->cachedSearchWindowSize = searchWindowSize;
		reservation->cachedUseSearchHistory = useSearchHistory;
	}

	LWLockRelease(&entry->memLock);
}

void
SvsMemorySetSearchScratchBytesPerQuery(Oid dbOid, Oid relid, uint64 bytesPerQuery)
{
	VamanaWorkerShmem *entry = VamanaWorkerLookupSlot(dbOid);
	SvsMemReservation *reservation;

	Assert(OidIsValid(relid));

	if (entry == NULL)
		return;

	LWLockAcquire(&entry->memLock, LW_EXCLUSIVE);

	reservation = FindReservation(entry, relid);
	if (reservation != NULL)
		reservation->searchScratchBytesPerQuery = bytesPerQuery;

	LWLockRelease(&entry->memLock);
}

bool
SvsMemoryReserveSearchScratch(Oid dbOid, uint64 batchBytes)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	VamanaWorkerShmemHeader *header = VamanaWorkerHeader();
	uint64		budget;
	uint64		current;

	/* searchWorkMemMbOverride is guarded by the header lock, not memLock. */
	LWLockAcquire(header->lock, LW_SHARED);
	budget = SvsMemoryResolveSearchWorkMem(entry);
	LWLockRelease(header->lock);

	current = pg_atomic_read_u64(&entry->searchScratchBytesInFlight);
	for (;;)
	{
		if (current + batchBytes > budget)
			return false;

		if (pg_atomic_compare_exchange_u64(&entry->searchScratchBytesInFlight,
											&current, current + batchBytes))
			return true;

		/* CAS failure refreshed current to the live value; retry against it. */
	}
}

void
SvsMemoryReleaseSearchScratch(Oid dbOid, uint64 batchBytes)
{
	VamanaWorkerShmem *entry = LookupEntryOrError(dbOid);
	uint64		before = pg_atomic_read_u64(&entry->searchScratchBytesInFlight);

	for (;;)
	{
		uint64		updated = (batchBytes > before) ? 0 : before - batchBytes;

		if (pg_atomic_compare_exchange_u64(&entry->searchScratchBytesInFlight,
											&before, updated))
			break;
	}

	if (batchBytes > before)
		ereport(WARNING,
				(errmsg("SVS search-scratch accounting underflow releasing database %u: "
						"releasing %llu bytes but only %llu in flight",
						dbOid,
						(unsigned long long) batchBytes, (unsigned long long) before)));
}

uint64
SvsMemoryResolveResidencyBudget(const VamanaWorkerShmem *entry)
{
	int			overrideMb = entry->residencyMemoryMbOverride;
	int			resolvedMb = overrideMb > 0 ? overrideMb : vamana_default_residency_memory_mb;

	return (uint64) resolvedMb * 1024 * 1024;
}

uint64
SvsMemoryResolveSearchWorkMem(const VamanaWorkerShmem *entry)
{
	int			overrideMb = entry->searchWorkMemMbOverride;
	int			resolvedMb = overrideMb > 0 ? overrideMb : vamana_default_search_work_mem_mb;

	return (uint64) resolvedMb * 1024 * 1024;
}

/*
 * Called only from VamanaWorkerResetEntryState, at first construction (no
 * concurrent access possible yet) or slot release (caller already holds
 * the header lock exclusively and has ensured no worker or backend still
 * references entry). Must not acquire entry->memLock or the header lock
 * itself.
 */
void
SvsMemoryResetDatabaseAccounting(VamanaWorkerShmem *entry)
{
	VamanaWorkerShmemHeader *header = VamanaWorkerHeader();

	SubtractFloored(&header->totalBuildCommittedGlobal, entry->buildBytesCommitted,
					 "a released database's build commitment");
	SubtractFloored(&header->totalResidencyCommittedGlobal, entry->residencyBudget,
					 "a released database's residency budget");

	entry->residencyBudget = 0;
	entry->residencyBytesCommitted = 0;
	entry->buildBytesCommitted = 0;
	/* nextResidentGeneration is deliberately not reset here: a released
	 * slot's next occupant must not collide with a generation some
	 * backend's in-flight undo entry still cites. */
	pg_atomic_write_u64(&entry->searchScratchBytesInFlight, 0);

	for (int i = 0; i < VAMANA_MAX_INDEXES; i++)
		entry->reservations[i].relid = InvalidOid;

	for (int i = 0; i < SVS_MAX_PENDING_INSERT_RESERVATIONS; i++)
		entry->insertReservations[i].relid = InvalidOid;
}
