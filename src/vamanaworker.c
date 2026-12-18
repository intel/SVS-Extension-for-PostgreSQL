/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: PostgreSQL
 */

/*
 * vamanaworker.c
 *
 * Background worker for Vamana index.  A single dedicated process holds the
 * SVS index permanently and serves search requests from client backends via
 * shared memory.  Backends write query vectors into a per-backend slot and
 * wait on a shared latch; the worker drains all pending slots as one batch,
 * runs SVSSearch for each, and wakes the originating backends.
 *
 * This file contains: signal handlers, the main event loop and its helpers
 * (ProcessRequests, ProcessReloads), and the backend-side IPC API used by
 * client backends to submit operations and wait for results.
 */

#include "postgres.h"

#include "vamana.h"
#include "vamana_checkpoint.h"
#include "vamana_replication.h"
#include "vamana_subxact_guard.h"
#include "svs_index_residency.h"
#include "svs_slot_naming.h"
#include "vamanaworker.h"
#include "svs_cpu_slots.h"
#include "svs_wrapper.h"

#include "access/xact.h"
#include "commands/dbcommands.h"
#include "miscadmin.h"
#include "postmaster/bgworker.h"
#include "replication/slot.h"
#include "replication/walreceiver.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/lwlock.h"
#include "storage/procarray.h"
#include "tcop/tcopprot.h"
#include "utils/injection_point.h"
#include "utils/inval.h"
#include "utils/timestamp.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

/*
 * PG 17 renamed BackendId/MyBackendId → ProcNumber/MyProcNumber.
 * PG_WAIT_EXTENSION moved from pgstat.h to utils/wait_classes.h in PG 17.
 */
#if PG_VERSION_NUM >= 170000
#include "storage/procnumber.h"
#include "utils/wait_classes.h"
#define VAMANA_MY_SLOT_IDX		((int) MyProcNumber)
#else
#include "pgstat.h"
#define VAMANA_MY_SLOT_IDX		(MyBackendId - 1)
#endif

/* -----------------------------------------------------------------------
 * Signal flags (worker process only)
 * ----------------------------------------------------------------------- */

static volatile sig_atomic_t worker_got_sigterm = false;
static volatile sig_atomic_t worker_got_sighup = false;

/*
 * Suppresses VamanaRelcacheCallback-driven eviction for every relid, not just
 * whichever one a caller is working on: any transaction opened while this is
 * true can have an unrelated cached relid's queued invalidation delivered on
 * its StartTransactionCommand. DROP INDEX reaches the worker through
 * VamanaReplicationQueueDropAtCommit, not this callback, so suppressing here
 * cannot miss a drop.
 *
 * Every caller must save the prior value and restore it on all exit paths,
 * including errors, rather than force it to false: that is what lets callers
 * nest inside a caller that already holds its own suppressed span.
 */
bool		vamana_eviction_suppressed = false;

/*
 * Set by VamanaRelcacheCallback when a relid outside the cache is invalidated;
 * cleared by the main loop after it reconciles.  A standby has no other signal
 * that a vamana index was created or dropped on the primary.
 */
static bool	standbyRediscoverPending = false;

/*
 * The parked search-slot set this worker converges to its own published
 * search-thread grant.  One set per worker process, created once in
 * VamanaWorkerMain and released on every exit path via the before_shmem_exit
 * callback below, never on a single code path alone.
 */
static SvsSlotSet *VamanaWorkerSearchSlots = NULL;

/* When this process began serving, for judging its uptime at exit. */
static TimestampTz VamanaWorkerStartTime = 0;

/* -----------------------------------------------------------------------
 * Signal handlers (worker process only)
 * ----------------------------------------------------------------------- */

static void
VamanaWorkerSigterm(SIGNAL_ARGS)
{
	int			save_errno = errno;

	/*
	 * Record durable shutdown intent and raise a catchable cancel so any core
	 * primitive blocked in a CHECK_FOR_INTERRUPTS wait (e.g. the decoding
	 * startpoint scan during slot creation) unwinds via ERROR back to the main
	 * loop, which then drains and exits.  A catchable cancel, not ProcDiePending:
	 * FATAL here would abandon the drain.  Guarded like core's
	 * StatementCancelHandler so we do not joggle proc_exit.
	 */
	if (!proc_exit_inprogress)
	{
		worker_got_sigterm = true;
		InterruptPending = true;
		QueryCancelPending = true;
	}
	SetLatch(MyLatch);
	errno = save_errno;
}

static void
VamanaWorkerSighup(SIGNAL_ARGS)
{
	int			save_errno = errno;

	worker_got_sighup = true;
	SetLatch(MyLatch);
	errno = save_errno;
}

bool
VamanaShutdownCancelPending(void)
{
	return worker_got_sigterm && geterrcode() == ERRCODE_QUERY_CANCELED;
}

/*
 * VamanaWorkerStopAccepting: close the request intake with a full barrier so
 * the drain's final sweep is ordered after every enqueue that observed the
 * worker as accepting.  The full barrier is required: the enqueue side pairs
 * its accepting load with a write barrier over the slot metadata, and a plain
 * store would not establish the store/load ordering.
 */
static void
VamanaWorkerStopAccepting(void)
{
	pg_atomic_write_membarrier_u32(&VamanaWorkerShmemPtr->accepting, 0);
}

/*
 * Release every held search slot on the way out, on any exit path: a
 * controlled ereport(FATAL) unwinds through proc_exit without running the
 * clean-shutdown code in VamanaWorkerDrainAndStop, so a callback registered
 * once at slot-set creation is the only place guaranteed to run before this
 * process's slots stop counting against max_parallel_workers. A true signal
 * death takes the whole instance down and restarts everything, so there is
 * no orphan for this callback to clean up in that case.
 */
static void
VamanaWorkerReleaseSearchSlotsOnExit(int code, Datum arg)
{
	INJECTION_POINT("vamana-search-slot-release-crash", NULL);

	SvsSlotSetReleaseAll(VamanaWorkerSearchSlots);
}

/*
 * A launcher learns of the exit of a worker it registered from the postmaster's
 * notification and settles it through the bgworker handle.  A worker that
 * outlived its launcher (bgw_notify_pid names a process that no longer exists)
 * has neither, so it reports its own exit: it charges its death to the backoff,
 * unless the launcher asked it to stop, and wakes the launcher so the respawn
 * does not wait out the launcher's naptime.
 *
 * Intake is closed first so that a launcher woken before this process has left
 * the process array can tell a worker on its way out from a healthy one.  Locks
 * are dropped before taking any: an ERROR promoted to FATAL does not release
 * them before this callback runs.
 */
static void
VamanaWorkerReportExitOnExit(int code, Datum arg)
{
	pid_t		launcherPid = SvsGetLauncherPid();

	if (launcherPid == 0 || launcherPid == MyBgworkerEntry->bgw_notify_pid)
		return;

	LWLockReleaseAll();
	VamanaWorkerStopAccepting();

	if (!pg_atomic_read_u32(&VamanaWorkerShmemPtr->stopRequested))
	{
		long		uptimeMs = TimestampDifferenceMilliseconds(VamanaWorkerStartTime,
															   GetCurrentTimestamp());

		VamanaWorkerBackoffRecordDeath(MyDatabaseId,
									   uptimeMs >= VAMANA_BACKOFF_DWELL_RESET_MS);
	}

	SvsKickLauncher();
}

/*
 * SvsSlotOwnerAliveFn for search slot sets created with a valid dbOid; see
 * SvsSlotSetCreate.  Resolved by name in the parked slot's own process, so it
 * must stay PGDLLEXPORT.
 */
PGDLLEXPORT bool
SvsSlotOwnerIsAlive(Oid dbOid, pid_t ownerPid)
{
	VamanaWorkerShmem *entry = VamanaWorkerLookupSlot(dbOid);

	return entry != NULL && entry->workerPid == ownerPid;
}

/* -----------------------------------------------------------------------
 * Worker main loop helpers
 * ----------------------------------------------------------------------- */

/*
 * VamanaWorkerDispatchWriteSlot
 *
 * Route one non-SEARCH slot to its kind-specific processor.  Parallels
 * VamanaWorkerDispatchBatch on the search side.
 */
static void
VamanaWorkerDispatchWriteSlot(int slotIdx)
{
	VamanaWorkerSlot *slot = &VamanaWorkerShmemPtr->slots[slotIdx];

	if (slot->slotKind == VAMANA_SLOTKIND_LOAD)
		VamanaWorkerProcessLoadSlot(slotIdx);
	else if (slot->slotKind == VAMANA_SLOTKIND_WARMUP)
		VamanaWorkerProcessWarmupSlot(slotIdx);
	else
		VamanaWorkerProcessWriteSlot(slotIdx);
}

/*
 * VamanaWorkerProcessRequests
 *
 * Collect all PENDING slots, transition each to either PROCESSING (accepted
 * for dispatch below) or ERROR (rejected outright: a write-kind request on a
 * role that cannot execute writes). SEARCH slots are batched and dispatched
 * together via VamanaWorkerDispatchBatch. Write slots (INSERT/DELETE/
 * MAINTENANCE) are processed individually via VamanaWorkerDispatchWriteSlot,
 * which holds LW_EXCLUSIVE for the duration. After all processing, wake
 * every waiting backend.
 */
static void
VamanaWorkerProcessRequests(void)
{
	int		   *searchPending;
	int		   *writePending;
	int			numSearch = 0;
	int			numWrite = 0;
	int			maxBatch;
	int			numTotal = 0;
	int		   *allPending;
	bool		acceptsWrites = VamanaGetReplayRole()->processes_write_ipc;

	/* Test hook: TAP parks the worker here so concurrently submitted searches
	 * accumulate as PENDING and are collected in one pass. */
	INJECTION_POINT("vamana-worker-before-collect-requests", NULL);

	maxBatch = (vamana_max_batch_size > 0) ? vamana_max_batch_size : MaxBackends;

	searchPending = palloc(MaxBackends * sizeof(int));
	writePending = palloc(MaxBackends * sizeof(int));
	allPending = palloc(MaxBackends * sizeof(int));

	/* Collect all PENDING slots (single worker, no contention here) */
	for (int i = 0;
		 i < VamanaWorkerShmemPtr->maxSlots && numTotal < maxBatch;
		 i++)
	{
		VamanaWorkerSlot *slot = &VamanaWorkerShmemPtr->slots[i];
		uint32		expected = VAMANA_SLOT_PENDING;

		if (pg_atomic_read_u32(&slot->status) != VAMANA_SLOT_PENDING)
			continue;

		/* Backend's abandon-path CAS can race this one. */
		INJECTION_POINT("vamana-worker-promote-before-write", NULL);

		if (!pg_atomic_compare_exchange_u32(&slot->status, &expected,
											VAMANA_SLOT_PROCESSING))
			continue;		/* the backend abandoned it first; leave it alone */

		allPending[numTotal++] = i;

		if (slot->slotKind == VAMANA_SLOTKIND_SEARCH)
			searchPending[numSearch++] = i;	/* searches run in either role */
		else if (acceptsWrites)
			writePending[numWrite++] = i;
		else
			VamanaWorkerFailSlot(slot,
								 "write requests are not accepted on a standby",
								 NULL, VAMANA_ERR_INTERNAL);
	}

	if (numTotal == 0)
	{
		pfree(searchPending);
		pfree(writePending);
		pfree(allPending);
		return;
	}

	ereport(DEBUG1,
			(errmsg("vamana worker: dispatching %d search + %d write request(s)",
					numSearch, numWrite)));

	if (numSearch > 0)
		VamanaWorkerDispatchBatch(searchPending, numSearch);

	for (int i = 0; i < numWrite; i++)
		VamanaWorkerDispatchWriteSlot(writePending[i]);

	/* Wake all waiting backends, including those just rejected above. */
	for (int i = 0; i < numTotal; i++)
	{
		VamanaWorkerSlot *slot = &VamanaWorkerShmemPtr->slots[allPending[i]];

		SetLatch(&slot->latch);
	}

	pfree(searchPending);
	pfree(writePending);
	pfree(allPending);
}

/*
 * VamanaWorkerProcessSlotDrops
 *
 * Drop the replication slots of indexes that were dropped while this worker was
 * holding their slot.  The backend committing the DROP must not wait for the
 * release, so it left the OID here (see VamanaWorkerRequestSlotDrop).
 *
 * Called from the top of the main loop and again from the shutdown sequence,
 * both points where this worker holds no slot of its own: acquisitions are
 * scoped to a single replay, snapshot-build, activation, or checkpoint-confirm
 * pass, so the drop cannot lose the race it was handed.  The cache entry goes
 * first because it owns a handle naming the slot.
 *
 * A FAILED or BUSY result is left queued instead of cleared, so it is
 * retried rather than silently abandoned after one attempt.  nextDropRetryAt
 * throttles that per-slot retry independently of the main loop's own
 * cadence, which, per VamanaWorkerActivateSnapshotsIncremental's comment
 * above, cannot be trusted to space calls out; without it a
 * persistently-failing drop (a foreign slot TryDropSlot now refuses, or a
 * slot someone else holds indefinitely) would re-attempt and re-log
 * thousands of times a second.  Local to this process: only this worker
 * ever consumes its own queue, so it needs no shared-memory counterpart.
 */
static TimestampTz nextDropRetryAt[VAMANA_MAX_SLOT_DROP_QUEUE];

#define VAMANA_SLOT_DROP_RETRY_INTERVAL_MS		1000

static void
VamanaWorkerProcessSlotDrops(void)
{
	TimestampTz now = GetCurrentTimestamp();

	for (int i = 0; i < VAMANA_MAX_SLOT_DROP_QUEUE; i++)
	{
		uint32		relid_u32;
		Oid			relid;
		VamanaSlotDropResult result;

		relid_u32 = pg_atomic_read_u32(
									   &VamanaWorkerShmemPtr->pendingSlotDrops[i].relid);
		if (relid_u32 == 0)
			continue;

		if (nextDropRetryAt[i] != 0 && now < nextDropRetryAt[i])
			continue;

		relid = (Oid) relid_u32;

		SetCurrentStatementStartTimestamp();
		StartTransactionCommand();
		PushActiveSnapshot(GetTransactionSnapshot());
		VamanaEvictCacheEntry(relid);
		PopActiveSnapshot();
		CommitTransactionCommand();

		result = VamanaReplicationDropIfExists(VamanaWorkerShmemPtr->dbOid, relid);

		if (result == VAMANA_SLOT_DROP_FAILED || result == VAMANA_SLOT_DROP_BUSY)
		{
			/*
			 * TryDropSlot (FAILED) or ReplicationSlotDrop itself (BUSY)
			 * already logged the underlying reason.  Leave the entry queued
			 * (a producer only ever claims a zeroed entry, so this one stays
			 * ours) and retry on a later pass instead of discarding it after
			 * one attempt; the alternative is a slot that leaks WAL forever
			 * with no further warning after this one.
			 */
			nextDropRetryAt[i] = TimestampTzPlusMilliseconds(now,
								VAMANA_SLOT_DROP_RETRY_INTERVAL_MS);
			if (result == VAMANA_SLOT_DROP_BUSY)
				ereport(WARNING,
						(errmsg("vamana worker: replication slot of removed index %u is still held; will retry",
								relid),
						 errhint("Drop it with pg_drop_replication_slot() once it is inactive, or let the retry pick it up.")));
			else
				ereport(WARNING,
						(errmsg("vamana worker: could not drop replication slot of removed index %u; will retry",
								relid)));
			continue;
		}

		nextDropRetryAt[i] = 0;

		/*
		 * Cleared once the attempt is over rather than before it, so a worker
		 * that dies partway leaves the request for its replacement; repeating a
		 * drop that already happened returns DONE.  A producer skips a non-zero
		 * entry and takes another, so holding this one meanwhile swallows
		 * nothing.
		 */
		pg_atomic_write_u32(
							&VamanaWorkerShmemPtr->pendingSlotDrops[i].relid, 0);

		ereport(LOG,
				(errmsg("vamana worker: dropped replication slot of removed index %u",
						relid)));
	}
}

/*
 * VamanaWorkerProcessReloads
 *
 * Check the reload queue for OIDs that backends have signaled need
 * reloading (after INSERT/UPDATE/DELETE/REINDEX).  For each pending OID,
 * reload the index from disk (or rebuild) and clear the queue entry.
 *
 * Must NOT use SIGUSR1: that signal is owned by PostgreSQL's ProcSignal
 * infrastructure.  This polling approach is the correct alternative.
 */
static void
VamanaWorkerProcessReloads(void)
{
	bool		anyReload = false;

	/*
	 * A backend sets evict_all when the per-OID queue overflows and the dropped
	 * OIDs are unknown.  Evict every cached entry so the next request for each
	 * reloads a fresh copy on demand.
	 */
	if (pg_atomic_exchange_u32(&VamanaWorkerShmemPtr->evict_all, 0) != 0)
	{
		ereport(LOG,
				(errmsg("vamana worker: evict_all set, evicting all cached indexes")));

		SetCurrentStatementStartTimestamp();
		StartTransactionCommand();
		PushActiveSnapshot(GetTransactionSnapshot());
		VamanaEvictAllCacheEntries();
		PopActiveSnapshot();
		CommitTransactionCommand();

		return;
	}

	{
		bool		prevSuppressed = vamana_eviction_suppressed;

		/*
		 * Suppress for the whole drain pass, not per item: a single DDL
		 * statement can deliver an unrelated cached relid's invalidation in
		 * more than one wave, and clearing between items would reopen the
		 * window for a wave that lands after one item's commit but before
		 * the next.
		 */
		vamana_eviction_suppressed = true;

		PG_TRY();
		{
			for (int i = 0; i < VAMANA_MAX_RELOAD_QUEUE; i++)
			{
				uint32		relid_u32;
				Oid			relid;

				relid_u32 = pg_atomic_read_u32(
											   &VamanaWorkerShmemPtr->reloadRequests[i].relid);
				if (relid_u32 == 0)
					continue;

				relid = (Oid) relid_u32;

				/*
				 * Clear the slot first (before loading) so that a new
				 * invalidation that arrives during the load is not silently
				 * lost.
				 */
				pg_atomic_write_u32(
									&VamanaWorkerShmemPtr->reloadRequests[i].relid, 0);

				ereport(LOG,
						(errmsg("vamana worker: reloading index %u", relid)));

				INJECTION_POINT("vamana-reload-before-txn-start", NULL);

				SetCurrentStatementStartTimestamp();
				StartTransactionCommand();
				PushActiveSnapshot(GetTransactionSnapshot());

				/*
				 * Evict only the in-process cache entry so
				 * VamanaWorkerGetOrLoadIndex picks up the fresh on-disk copy.
				 * Do NOT use VamanaInvalidateCache() here: that would delete
				 * the on-disk saved copy (preventing reload from disk) and
				 * re-signal the worker (causing a reload loop).  Run inside
				 * this transaction, not before it starts, so the durable
				 * residency row for an index that will never reload again
				 * (its catalog entry is gone) is actually retired rather
				 * than silently skipped for lack of an open transaction.
				 */
				VamanaEvictCacheEntry(relid);

				(void) VamanaWorkerGetOrLoadIndex(relid, NULL, false);

				PopActiveSnapshot();
				CommitTransactionCommand();

				anyReload = true;
			}

			vamana_eviction_suppressed = prevSuppressed;
		}
		PG_CATCH();
		{
			vamana_eviction_suppressed = prevSuppressed;
			PG_RE_THROW();
		}
		PG_END_TRY();
	}

	(void) anyReload;
}

/* -----------------------------------------------------------------------
 * Worker main entry point
 * ----------------------------------------------------------------------- */

/*
 * VACUUM FULL / CLUSTER replace the relfilenode without triggering any
 * extension AM callback.  This relcache callback catches those cases so the
 * BGW doesn't serve stale TIDs from the old heap.
 *
 * Invalidation callbacks can fire with no transaction open, so eviction
 * itself -- which durably retires the index's residency record and needs
 * one -- cannot happen here.  Queue it for the main loop's already
 * transactional reload/evict-all handling instead, the same deferral every
 * other reload trigger in this file already goes through.
 */
static void
VamanaRelcacheCallback(Datum arg, Oid relid)
{
	bool		wasCached = relid != InvalidOid && VamanaGetCache(relid) != NULL;

	if (relid == InvalidOid || !wasCached)
		standbyRediscoverPending = true;

	if (vamana_eviction_suppressed)
		return;

	if (relid == InvalidOid)
	{
		pg_atomic_write_u32(&VamanaWorkerShmemPtr->evict_all, 1);
		SetLatch(&VamanaWorkerShmemPtr->workerLatch);
	}
	else if (wasCached)
		VamanaWorkerSignalReload(relid);
}

/*
 * Trip the WAL-budget or invalidation valve for every cached index's slot.
 * Past max_slot_wal_size, a slot is cheaper to drop and rebuild from the heap
 * than to drain.  A slot core has already invalidated (most often a standby
 * recovery conflict against a primary catalog VACUUM while
 * hot_standby_feedback is off) can never resume decoding past that point, so
 * continuing to drain it would keep serving reads that silently stop
 * reflecting new writes with nothing surfacing the condition; rebuilding is
 * the only path back to a correct, bounded state and is checked first since
 * it is also the cheaper read.  Applies to primary and standby alike.
 */
static void
VamanaWorkerEnforceWalBudgetOnAllSlots(void)
{
	List	   *relids = VamanaGetAllCachedRelids();

	foreach_oid(relid, relids)
	{
		if (VamanaReplicationSlotIsInvalidated(relid))
		{
			ereport(LOG,
					(errmsg("vamana replay: slot for index %u is invalidated; "
							"rebuilding from heap", relid)));
			VamanaForceHeapRebuild(relid);

			/*
			 * The rebuild drops the slot along with the cache entry, with
			 * nothing left to decode new primary writes until a fresh slot
			 * exists.  The reconcile below only acts once the cache entry
			 * exists again, which happens on the next read's lazy reload,
			 * not here; create the replacement slot immediately so that
			 * reload finds it on disk and attaches to it the same way it
			 * would on an ordinary first boot, instead of leaving the index
			 * slot-less until some unrelated relcache invalidation happens
			 * to also set standbyRediscoverPending.
			 */
			VamanaReplicationCreate(VamanaWorkerShmemPtr->dbOid, relid);
			standbyRediscoverPending = true;

			/*
			 * The log line above says "rebuilding", not "caught up": this
			 * replacement slot still needs a running-xacts WAL record to
			 * resume active decoding, and core only emits one automatically
			 * from CreateCheckPoint() (LogStandbySnapshot's only caller,
			 * gated on !shutdown && XLogStandbyInfoActive()).  Absent other
			 * activity forcing an earlier checkpoint, this index can sit at
			 * the heap snapshot above for up to checkpoint_timeout (5
			 * minutes by default) before it decodes anything new.  This is
			 * the same bound an ordinary first-boot standby slot is already
			 * subject to, not something this rebuild path introduces.
			 */
			continue;
		}

		if (VamanaReplicationSlotWalLagExceeds(relid, vamana_max_slot_wal_size_mb))
		{
			ereport(LOG,
					(errmsg("vamana replay: slot for index %u exceeds "
							"max_slot_wal_size (%d MB); rebuilding from heap",
							relid, vamana_max_slot_wal_size_mb)));
			VamanaForceHeapRebuild(relid);
		}
	}
}

/* Minimum spacing between activation attempts for the same index's slot. */
#define VAMANA_SNAPSHOT_ACTIVATE_INTERVAL_MS	200

/*
 * Advance each cached index's slot toward snapshot consistency, one bounded
 * WAL scan per pass, until VamanaReplicationSlotIsConsistent is true.  Primary
 * only: a standby drives the same underlying call from
 * VamanaStandbyActivateSlotBounded via VamanaReconcileStandbyCache instead.
 *
 * Consistency is not on any request's critical path today (a primary applies
 * writes directly via IPC, never by decoding its own slot), so this is purely
 * a best-effort head start on the serialized snapshot a future crash restart
 * or standby bootstrap could use; stopping the per-index scan the moment
 * VamanaReplicationSlotIsConsistent flips true keeps the cost bounded by the
 * number of cached indexes rather than by how much WAL has accumulated.
 *
 * The main loop's own cadence cannot be trusted to space these out: a
 * backlog of unrelated write requests keeps it from ever reaching its idle
 * WaitLatch, so it can call this function thousands of times a second.
 * VamanaReplicationActivateSlotBounded rescans from restart_lsn on every
 * call regardless of prior progress, so doing that thousands of times a
 * second is a spin even though no individual call blocks;
 * nextSnapshotActivateAttempt caps each index's retry rate independently of
 * how often this function itself gets called.
 *
 * VamanaReplicationActivateSlotBounded decodes WAL, which opens its own
 * transaction and can deliver a relcache invalidation queued for any other
 * cached index since this worker last checked; suppressed for the whole
 * sweep, not per index, for the same reason as the reload drain loop.
 */
static void
VamanaWorkerActivatePendingSnapshots(void)
{
	Oid			dbOid = VamanaWorkerShmemPtr->dbOid;
	List	   *relids = VamanaGetAllCachedRelids();
	TimestampTz now = GetCurrentTimestamp();
	bool		prevSuppressed = vamana_eviction_suppressed;

	vamana_eviction_suppressed = true;

	PG_TRY();
	{
		foreach_oid(relid, relids)
		{
			VamanaIndexCache *cache = VamanaGetCache(relid);

			if (cache == NULL || VamanaReplicationSlotIsConsistent(dbOid, relid))
				continue;

			if (cache->nextSnapshotActivateAttempt != 0 &&
				cache->nextSnapshotActivateAttempt > now)
				continue;

			VamanaReplicationActivateSlotBounded(dbOid, relid);
			cache->nextSnapshotActivateAttempt =
				TimestampTzPlusMilliseconds(now, VAMANA_SNAPSHOT_ACTIVATE_INTERVAL_MS);
		}

		vamana_eviction_suppressed = prevSuppressed;
	}
	PG_CATCH();
	{
		vamana_eviction_suppressed = prevSuppressed;
		PG_RE_THROW();
	}
	PG_END_TRY();
}

/*
 * Drain each cached index's replication slot into its in-memory graph.
 * Standby-only: a primary's write-IPC path already applies every change a
 * decode would replay.
 */
static void
VamanaWorkerDrainAllSlots(void)
{
	List	   *relids;

	VamanaWorkerEnforceWalBudgetOnAllSlots();

	relids = VamanaGetAllCachedRelids();
	foreach_oid(relid, relids)
		VamanaReplicationDrainSlot(relid);
}

/*
 * Counter-maintenance policy.  indexCount tracks live vamana indexes via
 * CREATE/DROP commit-deltas plus a startup seed — a write path that exists only
 * on the primary.  A standby has no delta path and cannot run the seed, so its
 * counter is not maintained and readers must treat it as absent, not stale.
 */
bool
VamanaIndexCountIsMaintained(void)
{
	return VamanaNodeIsPrimary();
}

/*
 * Worker-lifetime state for the zero-index log-once.  A worker serves one
 * database, so "have I already warned?" is process-local and needs no lock.
 * dbname is captured once in the startup transaction (a catalog lookup in the
 * txn-less heartbeat loop would segfault).
 */
typedef struct VamanaZeroIndexState
{
	char	   *dbname;			/* TopMemoryContext-owned; worker lifetime */
	bool		warned;			/* true once warned; re-armed on return to nonzero */
} VamanaZeroIndexState;

/*
 * Capture this database's name into TopMemoryContext for the worker's lifetime.
 * Must run inside a transaction: get_database_name reads a catalog.
 */
static char *
VamanaWorkerCaptureDatabaseName(void)
{
	char	   *name = get_database_name(MyDatabaseId);

	return name != NULL ? MemoryContextStrdup(TopMemoryContext, name) : NULL;
}

/*
 * Emit one LOG when this worker's index count reaches zero, once per transition
 * into that state, re-arming when the count returns to nonzero.  Primary-only:
 * indexCount is meaningless where it is not maintained.  Runs in the txn-less
 * heartbeat loop, so it reads only the atomic and the pre-captured name.
 */
static void
VamanaWorkerMaybeWarnZeroIndex(VamanaZeroIndexState *state)
{
	if (!VamanaIndexCountIsMaintained())
		return;

	if (pg_atomic_read_u32(&VamanaWorkerShmemPtr->indexCount) == 0)
	{
		if (!state->warned)
		{
			char		safeDatname[NAMEDATALEN * 4];

			CopySanitizedDatname(safeDatname, sizeof(safeDatname), state->dbname);
			ereport(LOG,
					(errmsg("vamana worker for database \"%s\" has no Vamana indexes",
							safeDatname),
					 errhint("consider removing its row from vamana_databases")));
			state->warned = true;
		}
	}
	else
		state->warned = false;
}

/*
 * Seed indexCount to the live count of vamana indexes in this database.
 *
 * indexCount otherwise only moves on CREATE/DROP commit-deltas, so after a
 * postmaster restart a fully-populated database would read zero until the next
 * DDL — misinforming the zero-index log-once, the SRF, and the BEFORE DELETE gate.
 *
 * This is the single absolute write to the counter; CREATE/DROP are relative
 * deltas.  The ordering holds because the worker performs this in its own
 * startup transaction, before the heartbeat loop, and a backend's CREATE/DROP
 * cannot commit a delta until the database is already being served.
 *
 * Primary-only and caller-gated on VamanaIndexCountIsMaintained().  Must run
 * inside the worker's startup transaction (VamanaWorkerEnumerateIndexes needs
 * a live transaction and snapshot).
 */
void
VamanaWorkerSeedIndexCount(void)
{
	List	   *relids = VamanaWorkerEnumerateIndexes();

	pg_atomic_write_u32(&VamanaWorkerShmemPtr->indexCount,
						(uint32) list_length(relids));
	list_free(relids);
}

typedef struct SeedDurableResidencyArgs
{
	Oid			relid;
	uint64		durableBytes;
} SeedDurableResidencyArgs;

static void
SeedDurableResidencyBody(void *arg)
{
	SeedDurableResidencyArgs *args = (SeedDurableResidencyArgs *) arg;

	SvsMemorySeedDurableResidency(VamanaWorkerShmemPtr->dbOid, args->relid, args->durableBytes);
}

static void
SeedDurableResidencyGuarded(Oid relid, uint64 durableBytes)
{
	SeedDurableResidencyArgs args = {relid, durableBytes};
	VamanaSubXactResult result = VamanaRunInSubXact(SeedDurableResidencyBody, &args, NULL);

	if (!result.succeeded)
	{
		ereport(WARNING,
				(errmsg("vamana worker: durable residency seed for index %u failed, will retry",
						relid),
				 errdetail("%s", result.edata->message)));
		FreeErrorData(result.edata);
	}
}

/*
 * An index dropped while the worker was down leaves its RESIDENT
 * reservation stale -- nothing reloads it, and relcache invalidation only
 * evicts entries already in this (freshly started, empty) process's cache.
 *
 * Deliberately does not reset every reservation to 0 and re-derive it by
 * measurement: a live index's RESIDENT reservation is a persistent fact
 * that survives the restart untouched. Resetting it would open a window,
 * between the reset and the first re-measure, where a concurrent check of
 * a lowered residency_memory override (see the decrease-validation trigger
 * on vamana_databases) reads zero committed bytes for an index that is
 * still fully resident, and could wave through a decrease the graph cannot
 * survive. Keeping the reservation means the counter never understates
 * what is actually loaded.
 */
static void
VamanaWorkerReconcileResidencyOnStartup(void)
{
	List	   *liveRelidsList = VamanaWorkerEnumerateIndexes();
	int			numLive = list_length(liveRelidsList);
	Oid		   *liveRelids = palloc(sizeof(Oid) * numLive);
	Oid			droppedRelids[VAMANA_MAX_INDEXES];
	int			numDropped;
	int			i = 0;

	foreach_oid(relid, liveRelidsList)
		liveRelids[i++] = relid;

	SvsMemoryReconcileResidentReservations(VamanaWorkerShmemPtr->dbOid,
											liveRelids, numLive,
											droppedRelids, &numDropped);

	for (i = 0; i < numDropped; i++)
		SvsIndexResidencyRecordUnload(droppedRelids[i]);

	/*
	 * A postmaster restart (unlike a plain worker-process crash) reinitializes
	 * shared memory, so the pass above has nothing to preserve: every live
	 * relid starts with no reservation at all, reading 0 until its own lazy
	 * reload. Seed each from its durable record now, so the committed total
	 * is already correct the moment this worker reports live, not only after
	 * something happens to query it.
	 */
	{
		uint64	   *durableBytes = palloc(sizeof(uint64) * numLive);

		SvsIndexResidencyReadBytesForRelids(VamanaWorkerShmemPtr->dbOid, liveRelids, numLive, durableBytes);
		for (i = 0; i < numLive; i++)
			if (durableBytes[i] > 0)
				SeedDurableResidencyGuarded(liveRelids[i], durableBytes[i]);
		pfree(durableBytes);
	}

	/*
	 * The pass above only catches an index whose reservation was dropped
	 * just now; it never revisits a durable row whose index was already
	 * evicted before this startup. Sweep the durable table directly
	 * against the same live enumeration so a row like that does not
	 * survive indefinitely.
	 */
	SvsIndexResidencyReconcileOrphans(VamanaWorkerShmemPtr->dbOid, liveRelids, numLive);

	list_free(liveRelidsList);
	pfree(liveRelids);
}

/*
 * VamanaTryCheckpointCachedIndex
 *
 * Attempt one index's checkpoint, absorbing any error so a single bad index
 * cannot take its caller down with it. On failure, any open transaction is
 * aborted, the error is reported but not re-raised, and the caller's memory
 * context is restored explicitly. The explicit restore matters because an
 * error raised before VamanaCheckpointCachedIndex starts its transaction
 * leaves CurrentMemoryContext pointing at ErrorContext, and in that case
 * AbortCurrentTransaction() is a no-op (nothing is open to abort), so it
 * never performs its usual side effect of switching back to the caller's
 * context. The caller decides what, if anything, to log about the skip.
 */
static bool
VamanaTryCheckpointCachedIndex(VamanaIndexCache *cache)
{
	MemoryContext oldcontext = CurrentMemoryContext;

	/*
	 * volatile: read after PG_END_TRY() but assigned inside PG_CATCH(), so
	 * it must survive the longjmp back to the PG_TRY() setjmp point
	 * (-Wclobbered).
	 */
	volatile bool succeeded;

	PG_TRY();
	{
		INJECTION_POINT("vamana-checkpoint-cached-index-error", NULL);
		succeeded = VamanaCheckpointCachedIndex(cache);
	}
	PG_CATCH();
	{
		EmitErrorReport();
		FlushErrorState();
		if (IsTransactionState())
			AbortCurrentTransaction();
		MemoryContextSwitchTo(oldcontext);
		succeeded = false;
	}
	PG_END_TRY();

	return succeeded;
}

/*
 * VamanaWorkerDrainFinalCheckpoint: flush every cached index to disk one last
 * time before exit.  Unlike the steady-state sweep this ignores ShouldCheckpoint
 * debounce.  Best-effort: one index's failure must not abandon the rest, so each
 * checkpoint runs under its own PG_TRY and a failure is logged and skipped.
 *
 * Bounded by svs.shutdown_drain_budget_ms, tested before each index so a slow
 * SVS-library checkpoint cannot hold the postmaster past its shutdown escalation
 * window.  The bound is granular, not hard: a single in-progress checkpoint is
 * not preemptible, so the real limit is the budget plus one checkpoint's worst
 * case.  Indexes not reached are left at their last debounced LSN and logged.
 *
 * Primary only.  A standby never persists (PerformCheckpoint asserts
 * !RecoveryInProgress), so the caller must not reach here in recovery.
 */
static void
VamanaWorkerDrainFinalCheckpoint(void)
{
	List	   *relids = VamanaGetAllCachedRelids();
	int			ncached = list_length(relids);
	int			ci = 0;
	TimestampTz	drainStart = GetCurrentTimestamp();

	foreach_oid(relid, relids)
	{
		VamanaIndexCache *cache = VamanaGetCache(relid);

		if (cache == NULL || !cache->isValid || cache->svsIndex == NULL)
		{
			ci++;
			continue;
		}

		if (TimestampDifferenceExceeds(drainStart, GetCurrentTimestamp(),
									   vamana_shutdown_drain_budget_ms))
		{
			ereport(LOG,
					(errmsg("vamana shutdown: drain budget of %d ms exhausted; "
							"%d of %d indexes not checkpointed",
							vamana_shutdown_drain_budget_ms, ncached - ci, ncached)));
			return;
		}

		if (!VamanaTryCheckpointCachedIndex(cache))
			ereport(LOG,
					(errmsg("vamana shutdown: index %u not checkpointed", relid)));

		INJECTION_POINT("vamana-drain-checkpoint-slow", NULL);

		pg_atomic_write_u64(&VamanaWorkerShmemPtr->heartbeat_ts,
							(uint64) GetCurrentTimestamp());

		ci++;
	}
}

/*
 * VamanaWorkerDrainAndStop: shutdown sequence run after the main loop breaks on
 * SIGTERM.  Owns the clean exit.  Defuses the cancel the handler raised so it
 * cannot re-fire inside shutdown's own transactions, drains, then exits.
 *
 * A standby feeds its index by decoding WAL and never persists, so it takes a
 * final slot drain instead of a checkpoint; a primary flushes every cached
 * index to disk.
 *
 * Handed-off slot drops are processed here too.  This worker is stopped because
 * its database was disabled or removed, and a removal releases the shmem entry
 * once this process is gone -- taking the queue with it -- so the last cycle
 * before exit is the last chance to honour them.
 */
static pg_noreturn void
VamanaWorkerDrainAndStop(void)
{
	QueryCancelPending = false;

	ereport(LOG, (errmsg("vamana background worker shutting down")));

	/*
	 * Close intake, then clear workerPid, then sweep once.  Backends re-check
	 * accepting after publishing their metadata, so anything published before
	 * the barrier is serviced by this final sweep; a late publisher sees intake
	 * closed and falls back to its own bounded wait.
	 */
	VamanaWorkerStopAccepting();
	VamanaWorkerShmemPtr->workerPid = 0;
	VamanaWorkerProcessRequests();

	VamanaWorkerProcessSlotDrops();

	if (VamanaGetReplayRole()->persists_index)
		VamanaWorkerDrainFinalCheckpoint();
	else
		VamanaWorkerDrainAllSlots();

	/*
	 * Zero the heartbeat now that draining is done, so a backend that reaches
	 * VamanaWorkerWaitUntilAvailable during the window before the replacement
	 * worker publishes its own pid sees "never beaten" rather than a heartbeat
	 * that ages into looking stale the longer this deliberate stop's window
	 * stays open.
	 */
	pg_atomic_write_u64(&VamanaWorkerShmemPtr->heartbeat_ts, 0);
	pg_atomic_write_u64(&VamanaWorkerShmemPtr->save_started_ts, 0);

	DisownLatch(&VamanaWorkerShmemPtr->workerLatch);
	proc_exit(0);
}

/*
 * Blocking slot-activation policy for VamanaReconcileStandbyCache: waits for
 * the primary's next xl_running_xacts if needed.  Only safe before workerPid
 * is published, since it can block the caller for as long as that record
 * takes to arrive.
 */
static void
VamanaStandbyActivateSlotBlocking(Oid relid)
{
	VamanaReplicationEnsureSlot(VamanaWorkerShmemPtr->dbOid, relid);
}

/*
 * Bounded slot-activation policy for VamanaReconcileStandbyCache: creates the
 * slot if missing (pins restart_lsn, does not block), then scans WAL only up
 * to the locally-replayed end.  Safe to call every main-loop pass; a pass
 * that does not reach consistency leaves the slot for the next pass to retry.
 */
static void
VamanaStandbyActivateSlotBounded(Oid relid)
{
	Oid					dbOid = VamanaWorkerShmemPtr->dbOid;
	VamanaIndexCache   *cache = VamanaGetCache(relid);

	if (cache == NULL)
		return;

	if (cache->replicationSlot == NULL)
	{
		VamanaReplicationCreate(dbOid, relid);
		cache->replicationSlot = VamanaReplicationOpen(dbOid, relid);
	}

	VamanaReplicationActivateSlotBounded(dbOid, relid);
}

/*
 * VamanaWorkerRunStartupTransaction: capture the database name for the
 * txn-less heartbeat loop, log readiness, reconcile stale residency
 * reservations, and seed indexCount from the live catalog (the last one
 * primary-only — a standby neither maintains the counter nor can run the
 * enumerating SPI).  Catalog access and SPI both require a live
 * transaction and snapshot, which only this call provides.
 */
static void
VamanaWorkerRunStartupTransaction(VamanaZeroIndexState *zeroIndexState, char *datname)
{
	char		safeDatname[NAMEDATALEN * 4];

	SetCurrentStatementStartTimestamp();
	StartTransactionCommand();
	PushActiveSnapshot(GetTransactionSnapshot());
	zeroIndexState->dbname = datname;
	CopySanitizedDatname(safeDatname, sizeof(safeDatname), zeroIndexState->dbname);
	ereport(LOG, (errmsg("vamana background worker started for database \"%s\"",
						 safeDatname)));
	VamanaWorkerReconcileResidencyOnStartup();
	if (VamanaIndexCountIsMaintained())
		VamanaWorkerSeedIndexCount();
	PopActiveSnapshot();
	CommitTransactionCommand();
}

/*
 * VamanaWorkerHandlePromotion: detect a standby -> primary flip since the
 * last call and, if one occurred, drain once more to absorb WAL that
 * streamed in before the flip.  PG hands the promoted primary the
 * standby-era logical slot intact, positioned at the last replay LSN, so
 * there is nothing to drop or recreate — only this one final drain before
 * steady-state writes take over via IPC.  Owns *wasReplayingWal end to end:
 * the caller neither reads it beforehand nor updates it after.
 */
static void
VamanaWorkerHandlePromotion(bool *wasReplayingWal, const VamanaReplayRole *role)
{
	if (*wasReplayingWal && !role->creates_slot_on_load)
	{
		ereport(LOG,
				(errmsg("vamana replay: standby promoted to primary; "
						"continuing replay on inherited slots")));
		VamanaWorkerDrainAllSlots();
	}
	*wasReplayingWal = role->creates_slot_on_load;
}

/*
 * VamanaWorkerCheckpointDueIndexes: flush each cached index whose debounce
 * policy says it is time.  The snapshot of OIDs is taken before the loop so
 * a mid-loop eviction does not invalidate the iterator; VamanaGetCache
 * returns NULL for any OID that was evicted by then.  One index's checkpoint
 * failure only skips that index; ShouldCheckpoint tries it again next cycle.
 *
 * Returns true if any index was actually saved this call, so
 * VamanaWorkerCatchUpSlots can skip its own slice whenever a save already
 * ran: PerformCheckpoint's save and a catch-up slice must never stack in
 * the same uninterrupted window.
 */
static bool
VamanaWorkerCheckpointDueIndexes(void)
{
	List	   *relids = VamanaGetAllCachedRelids();
	bool		savedAny = false;

	foreach_oid(relid, relids)
	{
		VamanaIndexCache *cache = VamanaGetCache(relid);
		bool		saved;
		TimestampTz now;

		if (cache == NULL || !ShouldCheckpoint(cache))
			continue;

		pg_atomic_write_u64(&VamanaWorkerShmemPtr->save_started_ts,
							(uint64) GetCurrentTimestamp());
		saved = VamanaTryCheckpointCachedIndex(cache);

		/*
		 * Refresh the heartbeat as the save ends: the last one predates the
		 * save, and would otherwise read as stale until the next loop pass.
		 * save_ended_ts must be visible before save_started_ts clears, so a
		 * backend never sees neither (VamanaWorkerSavedSince).
		 */
		now = GetCurrentTimestamp();
		pg_atomic_write_u64(&VamanaWorkerShmemPtr->heartbeat_ts, (uint64) now);
		pg_atomic_write_u64(&VamanaWorkerShmemPtr->save_ended_ts, (uint64) now);
		pg_write_barrier();
		pg_atomic_write_u64(&VamanaWorkerShmemPtr->save_started_ts, 0);

		if (!saved)
			ereport(LOG,
					(errmsg("vamana checkpoint: index %u not checkpointed this cycle, will retry",
							relid)));
		else
			savedAny = true;
	}

	return savedAny;
}

/* Minimum spacing between catch-up slices, worker-wide. */
#define VAMANA_SLOT_CATCHUP_INTERVAL_MS 1000

/*
 * Consecutive attempt opportunities this worker may defer in a row because
 * each one happened to coincide with a save, before it runs a slice anyway.
 * Deferring once avoids stacking a slice's budget on top of a save that
 * just ran in the same uninterrupted window; deferring forever does not
 * avoid that, it just moves the slot's lag bound from "bounded" to
 * "unbounded whenever checkpoints keep landing on every attempt," which an
 * operator who configures aggressive simple-mode checkpointing
 * (svs.checkpoint_operations or svs.checkpoint_interval set low) can
 * trigger on an otherwise healthy, continuously-writing primary.  Capping
 * the defer streak guarantees catch-up a turn at least once every
 * (VAMANA_CATCHUP_MAX_CONSECUTIVE_SAVE_DEFERS + 1) attempt opportunities,
 * independent of checkpoint cadence.
 */
#define VAMANA_CATCHUP_MAX_CONSECUTIVE_SAVE_DEFERS 5

/*
 * Process-local: which cached index's catch-up this worker served last, when
 * it may next attempt one at all, and how many attempt opportunities in a
 * row it has deferred because each coincided with a save.  All reset to
 * "eligible now" / zero by their zero value; none need to survive a worker
 * restart.
 */
static Oid			vamanaCatchUpRoundRobinRelid = InvalidOid;
static TimestampTz	vamanaNextCatchUpAttempt = 0;
static int			vamanaConsecutiveSaveDefers = 0;

/*
 * VamanaWorkerCatchUpSlots
 *
 * Primary only.  Spends about Min(1000, svs.worker_timeout_ms / 5) ms of
 * wall clock catching up one cached index's replication slot
 * (VamanaReplicationCatchUpSlot), round-robinning across cached indexes one
 * per call so a single large backlog cannot starve the others.  Called at
 * most once per VAMANA_SLOT_CATCHUP_INTERVAL_MS, so the worker stays at
 * least half free for IPC while a backlog drains.  A slice can overrun its
 * budget by one RUNNING_XACTS decode, which writes snapshot and slot files
 * and so has no fixed bound on slow storage; the worker serves no IPC until
 * the slice returns (see VamanaReplicationCatchUpSlot).  Each attempt that
 * coincides with a save in the same iteration (VamanaWorkerCheckpointDueIndexes
 * returned true) defers rather than stacking a slice's budget on top of the
 * save, up to VAMANA_CATCHUP_MAX_CONSECUTIVE_SAVE_DEFERS times in a row,
 * after which it runs anyway so sustained checkpoint pressure cannot starve
 * it indefinitely.
 *
 * A slice that exhausts its budget without moving restart_lsn backs that
 * index off exponentially (cache->catchUpBackoffMs, 1 s doubling to a 60 s
 * cap) rather than spending the same share of the worker on it forever;
 * this is the only defense against the two cases where decoding cannot move
 * the slot no matter how many slices it gets: a long-open transaction
 * pinning the slot's restart point, or a running-xacts gap wider than one
 * slice.  Any progress resets the backoff.
 */
static void
VamanaWorkerCatchUpSlots(bool savedThisIteration)
{
	TimestampTz	now;
	List	   *relids;
	int			n;
	int			startIdx;
	int			budgetMs;

	now = GetCurrentTimestamp();
	if (vamanaNextCatchUpAttempt != 0 && vamanaNextCatchUpAttempt > now)
		return;

	if (savedThisIteration &&
		vamanaConsecutiveSaveDefers < VAMANA_CATCHUP_MAX_CONSECUTIVE_SAVE_DEFERS)
	{
		vamanaConsecutiveSaveDefers++;
		vamanaNextCatchUpAttempt = TimestampTzPlusMilliseconds(now, VAMANA_SLOT_CATCHUP_INTERVAL_MS);
		return;
	}

	vamanaConsecutiveSaveDefers = 0;

	relids = VamanaGetAllCachedRelids();
	n = list_length(relids);
	if (n == 0)
	{
		list_free(relids);
		return;
	}

	budgetMs = Min(1000, vamana_worker_timeout_ms / 5);

	startIdx = 0;
	if (OidIsValid(vamanaCatchUpRoundRobinRelid))
	{
		int			i = 0;

		foreach_oid(relid, relids)
		{
			if (relid == vamanaCatchUpRoundRobinRelid)
			{
				startIdx = (i + 1) % n;
				break;
			}
			i++;
		}
	}

	for (int tries = 0; tries < n; tries++)
	{
		int					idx = (startIdx + tries) % n;
		Oid					relid = list_nth_oid(relids, idx);
		VamanaIndexCache   *cache = VamanaGetCache(relid);
		VamanaCatchUpResult	result;

		if (cache == NULL || cache->replicationSlot == NULL)
			continue;

		if (cache->nextCatchUpAttempt != 0 && cache->nextCatchUpAttempt > now)
			continue;

		if (!VamanaReplicationCatchUpSlot(relid, budgetMs, &result))
			continue;

		vamanaCatchUpRoundRobinRelid = relid;

		if (result.skippedNoLag || result.endRestartLsn > result.startRestartLsn)
		{
			cache->catchUpBackoffMs = 0;
			cache->nextCatchUpAttempt = 0;
		}
		else
		{
			int			backoff = (cache->catchUpBackoffMs == 0)
				? 1000
				: Min(cache->catchUpBackoffMs * 2, 60000);

			cache->catchUpBackoffMs = backoff;
			cache->nextCatchUpAttempt = TimestampTzPlusMilliseconds(now, backoff);
		}

		break;
	}

	list_free(relids);
	vamanaNextCatchUpAttempt = TimestampTzPlusMilliseconds(now, VAMANA_SLOT_CATCHUP_INTERVAL_MS);
}

/*
 * Resize the worker's held search slots to the published grant and publish
 * how many it actually holds afterward: SvsSlotSetResize can silently hold
 * fewer than the target.
 */
static void
VamanaWorkerConvergeSearchSlots(void)
{
	int			grant = (int) pg_atomic_read_u32(&VamanaWorkerShmemPtr->grantedSearchThreads);
	int			held = SvsSlotSetResize(VamanaWorkerSearchSlots, grant);

	pg_atomic_write_u32(&VamanaWorkerShmemPtr->registeredSearchSlots, (uint32) held);
}

/*
 * Bootstrap the standby cache, announce readiness, then service requests until
 * a shutdown is requested.  A shutdown cancel raised anywhere in this span —
 * including the blocking slot activation that waits on the primary's WAL —
 * propagates out to the drain owner in VamanaWorkerMain rather than being
 * handled here.
 */
static void
VamanaWorkerServe(VamanaZeroIndexState *zeroIndexState, char *datname)
{
	/* Tracks the role era so VamanaWorkerHandlePromotion can detect a flip. */
	bool		wasReplayingWal;

	/*
	 * A standby has no demand path to populate its cache.  Do it up front, and
	 * before workerPid is set: blocking slot activation waits on the primary's
	 * WAL, which would starve the heartbeat if it ran inside the main loop.
	 */
	if (VamanaGetReplayRole()->creates_slot_on_load)
	{
		List *relids = VamanaWorkerEnumerateAllIndexes();

		(void) VamanaReconcileStandbyCache(relids, VamanaStandbyActivateSlotBlocking);
	}

	/*
	 * Test hook: holds a started worker short of liveness, with its search
	 * slots already converged on the grant published before it was spawned.
	 */
	INJECTION_POINT("vamana-worker-before-publish-pid", NULL);

	/* Non-zero pid marks the worker available to backends. */
	pg_atomic_write_membarrier_u32(&VamanaWorkerShmemPtr->accepting, 1);
	VamanaWorkerShmemPtr->workerPid = MyProcPid;

	/*
	 * The reconcile that spawned this worker published its grant before the
	 * spawn loop ran, and the postmaster's SIGUSR1 on worker start fires
	 * before workerPid above is set, so neither event wakes the launcher on
	 * this worker's 0-to-nonzero liveness transition. Nothing else shortens
	 * naptime, so without this kick a freshly enabled database would wait up
	 * to VAMANA_LAUNCHER_NAPTIME_MS for its grant. The reconcile it triggers
	 * also completes the database's memory admission, which the startup
	 * transaction's residency seed needs, so this kick must precede that
	 * transaction.
	 *
	 * Safe here: VamanaWorkerEntryIsLive only needs a non-zero workerPid and
	 * a non-stale heartbeat, and VamanaHeartbeatIsStale treats a never-beaten
	 * worker as live.
	 */
	SvsKickLauncher();

	VamanaWorkerRunStartupTransaction(zeroIndexState, datname);

	/*
	 * The kick above can be served before the startup transaction has seeded
	 * indexCount, in which case the launcher sees 0 after a restart and
	 * withholds the search claim from a database that has indexes. Kick again
	 * so a reconcile reads the seeded count.
	 */
	SvsKickLauncher();

	wasReplayingWal = VamanaGetReplayRole()->creates_slot_on_load;

	while (!worker_got_sigterm &&
		   !pg_atomic_read_u32(&VamanaWorkerShmemPtr->stopRequested))
	{
		int			rc;
		const VamanaReplayRole *role = VamanaGetReplayRole();

		/*
		 * An error-absorbing PG_CATCH that forgets to restore the caller's
		 * memory context leaves us in ErrorContext; the next
		 * FlushErrorState() anywhere in the worker would then free live
		 * loop data. Catch that here, at the next heartbeat, rather than as
		 * a wild read far from the cause.
		 */
		Assert(CurrentMemoryContext != ErrorContext);

		rc = WaitLatch(&VamanaWorkerShmemPtr->workerLatch,
					   WL_LATCH_SET | WL_TIMEOUT | WL_POSTMASTER_DEATH,
					   1000L,	/* 1-second heartbeat */
					   PG_WAIT_EXTENSION);

		ResetLatch(&VamanaWorkerShmemPtr->workerLatch);

		pg_atomic_write_u64(&VamanaWorkerShmemPtr->heartbeat_ts,
							(uint64) GetCurrentTimestamp());

		/* Test hook: forces an uncaught ERROR after a fresh heartbeat is published. */
		INJECTION_POINT("vamana-worker-tick-crash", NULL);

		if (rc & WL_POSTMASTER_DEATH)
		{
			DisownLatch(&VamanaWorkerShmemPtr->workerLatch);
			proc_exit(1);
		}

		/*
		 * stopRequested is the launcher's way of asking a worker it holds no
		 * BackgroundWorkerHandle for (one inherited live across the
		 * launcher's own restart) to stop: no signal is delivered, only this
		 * shared flag, so it is checked here the same as worker_got_sigterm.
		 */
		if (worker_got_sigterm || pg_atomic_read_u32(&VamanaWorkerShmemPtr->stopRequested))
			break;

		CHECK_FOR_INTERRUPTS();

		if (worker_got_sighup)
		{
			ProcessConfigFile(PGC_SIGHUP);
			worker_got_sighup = false;
			VamanaWorkerRefreshSearchScratchCosts();
		}

		VamanaWorkerProcessSlotDrops();

		VamanaWorkerProcessReloads();

		/*
		 * Converge held search slots on the published grant every heartbeat,
		 * not only when kicked. The launcher sets the worker latch only when
		 * grantedSearchThreads changes, and a control block survives a
		 * worker restart without a (de)reservation, so VamanaWorkerResetEntryState
		 * never re-arms that change notification across a restart into an
		 * already-settled grant. A kick-driven-only implementation would
		 * then hold zero slots indefinitely after such a restart. Do not
		 * remove this poll in favor of relying on the kick alone.
		 *
		 * Resize to exactly the published grant, which may be 0 for a
		 * database with no index yet; SvsCurrentSearchGrant()'s floor of 1
		 * is for search threads, not for parked slots.  No clamp of our own.
		 * The launcher owns the ceiling; a grant can never exceed
		 * MAX_PARALLEL_WORKER_LIMIT (1024) in the first place, so there is
		 * nothing here for a second clamp to guard against.
		 */
		VamanaWorkerConvergeSearchSlots();

		/*
		 * Process pending search requests on every iteration, not only when
		 * the latch was set.  A latch set can race WL_TIMEOUT attribution,
		 * leaving a PENDING slot unprocessed for up to 1 s otherwise.
		 */
		VamanaWorkerProcessRequests();

		VamanaWorkerMaybeWarnZeroIndex(zeroIndexState);

		if (!role->processes_write_ipc && standbyRediscoverPending)
		{
			List *relids;

			standbyRediscoverPending = false;
			relids = VamanaWorkerEnumerateAllIndexes();
			if (!VamanaReconcileStandbyCache(relids, VamanaStandbyActivateSlotBounded))
				standbyRediscoverPending = true;
			list_free(relids);
		}

		if (role->processes_write_ipc)
		{
			VamanaWorkerEnforceWalBudgetOnAllSlots();
			VamanaWorkerActivatePendingSnapshots();
			VamanaReplicationMaybeEmitRunningXactsStride();
		}
		else
		{
			/* Test hook: lets a test pin the standby's heap at a known state
			 * before the sweep below can act on an invalidated or over-budget
			 * slot. */
			INJECTION_POINT("vamana-worker-pre-drain", NULL);
			VamanaWorkerDrainAllSlots();
		}

		VamanaWorkerHandlePromotion(&wasReplayingWal, role);

		{
			bool savedThisIteration = VamanaWorkerCheckpointDueIndexes();

			if (role->processes_write_ipc)
				VamanaWorkerCatchUpSlots(savedThisIteration);
		}
	}
}

/*
 * Reset to a clean state after absorbing a shutdown cancel: release any slot
 * the interrupted replay held, abort its open transaction, and clear the error
 * so the drain runs on a well-defined footing.
 */
static void
VamanaWorkerResetAfterShutdownCancel(void)
{
	HOLD_INTERRUPTS();
	if (MyReplicationSlot != NULL)
		ReplicationSlotRelease();
	AbortOutOfAnyTransaction();
	FlushErrorState();
	RESUME_INTERRUPTS();
}

PGDLLEXPORT void
VamanaWorkerMain(Datum main_arg)
{
	/* Zero-index log-once state; dbname captured in the startup transaction. */
	VamanaZeroIndexState zeroIndexState = {0};
	char	   *datname;

	/*
	 * Set up signal handlers.  Do NOT override SIGUSR1: it is owned by
	 * PostgreSQL's ProcSignal infrastructure.
	 */
	pqsignal(SIGTERM, VamanaWorkerSigterm);
	pqsignal(SIGHUP, VamanaWorkerSighup);
	BackgroundWorkerUnblockSignals();

	/*
	 * wal_level is checked once, at launcher startup (VamanaLauncherMain):
	 * it is PGC_POSTMASTER and cannot change while the server runs, and the
	 * launcher never spawns a per-database worker unless that check already
	 * passed.
	 */

	BackgroundWorkerInitializeConnectionByOid(DatumGetObjectId(main_arg), InvalidOid, 0);

	INJECTION_POINT("vamana-worker-startup-crash", NULL);

	CacheRegisterRelcacheCallback(VamanaRelcacheCallback, (Datum) 0);

	/*
	 * Claim this database's control block and cache the pointer for the
	 * worker's lifetime.  Backends resolve the same block on demand via
	 * VamanaWorkerLookupSlot(MyDatabaseId).
	 */
	VamanaWorkerShmemPtr = VamanaWorkerReserveSlot(MyDatabaseId, NULL);
	if (VamanaWorkerShmemPtr == NULL)
		ereport(FATAL,
				(errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
				 errmsg("cannot start vamana worker: svs.max_databases (%d) already reached",
						max_vamana_databases)));

	/* Reservation is idempotent; refuse rather than steal a slot still owned by a live worker. */
	if (VamanaWorkerEntryIsLive(VamanaWorkerShmemPtr))
		ereport(FATAL,
				(errmsg("vamana worker: another worker is already serving database %u",
						MyDatabaseId)));

	/*
	 * A reused block may carry a previous instance's liveness state: a crash
	 * exits without releasing the slot, so its pid and heartbeat survive.  The
	 * worker owns these fields; reset them before announcing readiness.
	 *
	 * searchScratchBytesInFlight is the same kind of worker-owned state: it
	 * has no reload path to reconcile it the way residencyBytesCommitted
	 * gets corrected as each index reloads, so a crash mid-dispatch would
	 * otherwise leak it forever.
	 */
	VamanaWorkerShmemPtr->workerPid = 0;
	pg_atomic_write_u64(&VamanaWorkerShmemPtr->heartbeat_ts, 0);
	pg_atomic_write_u64(&VamanaWorkerShmemPtr->save_started_ts, 0);
	pg_atomic_write_u64(&VamanaWorkerShmemPtr->searchScratchBytesInFlight, 0);

	/*
	 * stopRequested is the launcher's ask, not the worker's: a previous
	 * instance stopping because it saw this flag set already exited, so a
	 * stale 1 here belongs to nothing running.  Left uncleared, a fresh
	 * worker would read it on its very first loop iteration and stop itself
	 * immediately, with no crash and no signal to explain why.
	 */
	pg_atomic_write_u32(&VamanaWorkerShmemPtr->stopRequested, 0);

	InitSharedLatch(&VamanaWorkerShmemPtr->workerLatch);
	OwnLatch(&VamanaWorkerShmemPtr->workerLatch);

	/*
	 * Own a slot set for the worker's lifetime, converged onto this
	 * database's published search-thread grant every heartbeat (see
	 * VamanaWorkerServe). A short transaction of its own: the name is needed
	 * here, before the serve loop, and the heartbeat loop that follows runs
	 * without a transaction, so it cannot re-enter the catalog to fetch it.
	 * The captured name is passed down to VamanaWorkerServe and on into
	 * VamanaWorkerRunStartupTransaction rather than fetched again there.
	 */
	StartTransactionCommand();
	PushActiveSnapshot(GetTransactionSnapshot());
	datname = VamanaWorkerCaptureDatabaseName();
	PopActiveSnapshot();
	CommitTransactionCommand();

	/*
	 * Registered before the slot release below so that, callbacks running in
	 * reverse order, the launcher is told only after the slots are free.
	 */
	VamanaWorkerStartTime = GetCurrentTimestamp();
	before_shmem_exit(VamanaWorkerReportExitOnExit, 0);

	VamanaWorkerSearchSlots = SvsSlotSetCreate(TopMemoryContext, "svs", datname,
												MyDatabaseId);
	before_shmem_exit(VamanaWorkerReleaseSearchSlotsOnExit, 0);

	/*
	 * Converge once here, before workerPid is published and before the
	 * kick in VamanaWorkerServe can trigger a reconcile of its own: the
	 * reconcile that decided to (re)spawn this worker publishes its
	 * grant before the spawn loop runs, so a reader could
	 * otherwise observe that published grant with this worker holding
	 * zero slots for as long as it takes this process to reach its own
	 * first heartbeat. Doing the same convergence read here as the
	 * per-heartbeat block below closes that gap; nothing here changes
	 * the target the worker converges to.
	 */
	VamanaWorkerConvergeSearchSlots();

	/*
	 * A standby's logical slot reads catalog rows the primary must not VACUUM
	 * away.  That protection depends on hot_standby_feedback pinning the
	 * primary's catalog_xmin; without it the slot is silently invalidated and
	 * replay stops.  Warn loudly rather than fail: the node still serves reads
	 * from the base-backup index, just without live replay.
	 */
	if (VamanaGetReplayRole()->creates_slot_on_load && !hot_standby_feedback)
		ereport(WARNING,
				(errmsg("vamana replay on standby requires hot_standby_feedback = on"),
				 errhint("Set hot_standby_feedback = on and connect via primary_slot_name, "
						 "or the replication slot will be invalidated and replay will stop.")));

	VamanaWorkerResetStaleSlots();

	/*
	 * Own the drain: a SIGTERM raises a catchable cancel so a blocked primitive
	 * (e.g. the standby slot bootstrap's startpoint scan) unwinds here rather
	 * than at proc_exit.  Absorb only that cancel and fall through to the single
	 * drain; any other error re-throws and restarts the worker.
	 */
	PG_TRY();
	{
		VamanaWorkerServe(&zeroIndexState, datname);
	}
	PG_CATCH();
	{
		if (!VamanaShutdownCancelPending())
			PG_RE_THROW();
		VamanaWorkerResetAfterShutdownCancel();
	}
	PG_END_TRY();

	VamanaWorkerDrainAndStop();
}

/* -----------------------------------------------------------------------
 * Backend-side API
 * ----------------------------------------------------------------------- */

/*
 * VamanaHeartbeatIsStale: pure staleness test over a raw heartbeat value, the
 * raw start time of the index save in progress (0 if none), and a reference
 * clock.  A worker inside a save is stale only once the save has run longer
 * than svs.worker_startup_timeout_ms.  Otherwise, a worker that has never
 * beaten (rawHb == 0) is not stale, and one that has is stale once the most
 * recent beat is older than VAMANA_HEARTBEAT_STALE_MS, meaning the main loop
 * has stopped: hung inside a library call, unable to drain slots or update
 * its timestamp.
 *
 * One definition of "stale", shared by the live entry-path wrapper below and
 * the snapshot-path worker-state classifier.
 */
bool
VamanaHeartbeatIsStale(uint64 rawHb, uint64 rawSaveStart, TimestampTz now)
{
	long		age_ms;

	/*
	 * A save in progress stops the heartbeat for as long as the save runs,
	 * which for a large index or a slow disk is far longer than
	 * VAMANA_HEARTBEAT_STALE_MS.  Bound it the way loading an index at
	 * startup is bounded instead.
	 */
	if (rawSaveStart != 0)
		return (long) ((now - (TimestampTz) rawSaveStart) / 1000) >
			vamana_worker_startup_timeout_ms;

	if (rawHb == 0)
		return false;

	age_ms = (long) ((now - (TimestampTz) rawHb) / 1000);
	return age_ms > VAMANA_HEARTBEAT_STALE_MS;
}

/*
 * VamanaWorkerHeartbeatStale: entry-path wrapper reading the live atomic and
 * the current clock, then delegating to the pure kernel.
 */
static bool
VamanaWorkerHeartbeatStale(VamanaWorkerShmem *entry)
{
	return VamanaHeartbeatIsStale(pg_atomic_read_u64(&entry->heartbeat_ts),
								  pg_atomic_read_u64(&entry->save_started_ts),
								  GetCurrentTimestamp());
}

/*
 * VamanaWorkerEntryIsLive: true if a worker is currently, healthily serving
 * this entry.
 *
 * Process existence is checked first and is authoritative: PGPROC frees a
 * pid's slot immediately on exit, crash or not, so a dead pid can be told
 * apart from a live one instantly, with no timer involved.  A crashed
 * worker's pid can never pass this check, regardless of how recently it
 * last beat.
 *
 * Heartbeat staleness is checked only once existence is confirmed, and
 * answers a different question: a live pid that has stopped making
 * progress (hung inside a library call, not crashed).  Checking heartbeat
 * before pid existence would let a crashed worker's stale bookkeeping read
 * as live for up to VAMANA_HEARTBEAT_STALE_MS, racing a respawn decision
 * that already knows, from the process table, that no worker is running.
 * Keep pid existence first if this is ever touched again.
 */
bool
VamanaWorkerEntryIsLive(VamanaWorkerShmem *entry)
{
	if (entry->workerPid == 0 || BackendPidGetProc(entry->workerPid) == NULL)
		return false;

	return !VamanaWorkerHeartbeatStale(entry);
}

/*
 * VamanaWorkerFindActiveSlot: the control block iff a live worker is currently
 * serving this backend's database, else NULL.  NULL distinguishes only
 * "no ready worker" from "ready"; callers that must tell "database not enabled"
 * apart from "worker still starting" use VamanaWorkerLookupSlot directly.
 *
 * The liveness test runs outside the header lock by necessity:
 * VamanaWorkerEntryIsLive reaches BackendPidGetProc, which takes ProcArrayLock,
 * and that must not nest inside the header lock.  A stale yes/no costs one
 * retry, so the readers here tolerate it; a mutation would not.
 */
VamanaWorkerShmem *
VamanaWorkerFindActiveSlot(void)
{
	VamanaWorkerShmem *entry = VamanaWorkerLookupSlot(MyDatabaseId);

	if (entry == NULL || !VamanaWorkerEntryIsLive(entry))
		return NULL;

	return entry;
}

/*
 * VamanaWorkerIsAvailable: true if the worker is running and serving the
 * current backend's database.
 */
bool
VamanaWorkerIsAvailable(void)
{
	return VamanaWorkerFindActiveSlot() != NULL;
}

/*
 * VamanaWorkerAssertDatabase
 *
 * Answer only the config question: is this database enabled for vamana?  A
 * permanent misconfiguration must fail fast (no amount of waiting fixes it);
 * everything else returns silently and lets the liveness loop in
 * VamanaWorkerWaitUntilAvailable bound any transient.
 *
 * "No slot" is authoritative for "not configured" only after the launcher has
 * materialized the config table into shmem (initialScanDone).  Before that, an
 * enabled database is indistinguishable from an unconfigured one, so the guard
 * must not commit to an error.  A configured database whose slot could not be
 * reserved because the array is full is a distinct, separately-diagnosed error.
 */
void
VamanaWorkerAssertDatabase(void)
{
	/* Existence only; the pointer is not kept or written through. */
	if (VamanaWorkerLookupSlot(MyDatabaseId) != NULL)
		return;

	if (!VamanaWorkerInitialScanDone())
		return;

	/*
	 * An enabled database reaches this point only if its slot could not be
	 * reserved.  Reservation happens at PRE_COMMIT when enabled = true commits,
	 * and a full array fails that commit, so an enabled row is never visible
	 * without a slot.  This branch is therefore a defensive guard, unreachable
	 * through the catalog path; it diagnoses exhaustion distinctly from the
	 * not-enabled case below should the invariant ever be violated.
	 */
	if (VamanaWorkerSlotsExhausted())
		ereport(ERROR,
				(errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
				 errmsg("vamana worker slots exhausted"),
				 errhint("Increase svs.max_databases and restart the server.")));

	ereport(ERROR,
			(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
			 errmsg("vamana index is not enabled for this database"),
			 errhint("Enable it by inserting a row into vamana_databases for this database.")));
}

/*
 * VamanaWorkerWaitUntilAvailable
 *
 * Spin-wait for the background worker to finish startup.  Once the BGW sets
 * workerPid in shared memory this returns immediately.  If the worker does not
 * become available within vamana_worker_startup_timeout_ms milliseconds, an
 * ERROR is thrown so the caller gets an actionable message rather than silent
 * data loss or stale results.
 *
 * This uses a different timeout than vamana_worker_timeout_ms (IPC response
 * time) because startup can take well over 5 s when there are many large
 * indexes to deserialize from disk.
 */
void
VamanaWorkerWaitUntilAvailable(Oid indexRelid, const char *operation)
{
	VamanaWorkerShmem *entry;
	int			total_waited_ms = 0;

	/*
	 * An unconfigured database is a permanent error; no worker will ever serve
	 * it.  A configured-but-not-yet-reserved database is the normal startup
	 * window and must be waited out, so re-resolve the live slot each iteration
	 * rather than caching a pointer that does not exist yet.  AssertDatabase is
	 * re-called each iteration too: the instant initialScanDone flips true with
	 * still no slot, the next call throws the crisp config error instead of
	 * spinning to startup_timeout_ms.
	 */
	VamanaWorkerAssertDatabase();

	if (VamanaWorkerFindActiveSlot() != NULL)
		return;

	/*
	 * Two independent reasons to fail immediately rather than spin for
	 * startup_timeout_ms, checked before any waiting begins:
	 *
	 * Not enabled: a disabled (paused) or removed database's worker is not
	 * coming back, ever, so waiting out the full timeout only delays an
	 * outcome that is already certain.  This must be checked separately from
	 * heartbeat staleness, not inferred from it: a worker stopping through
	 * any deliberate path (restart, pause, respawn) clears heartbeat_ts on
	 * its way out, so a paused database's cleared heartbeat looks identical
	 * to a mid-restart one's -- only the catalog's enabled flag, mirrored
	 * here via dbEnabled, tells them apart.
	 *
	 * Stale heartbeat: a non-zero heartbeat that has aged past
	 * VAMANA_HEARTBEAT_STALE_MS with no live pid means the worker ran, then
	 * hung or died, while the database is still enabled -- there is no
	 * deliberate stop to explain the gap.  A stale-tolerant read: it only
	 * decides between erroring now and waiting, and this backend is about to
	 * wait anyway.
	 */
	entry = VamanaWorkerLookupSlot(MyDatabaseId);
	if (entry != NULL && pg_atomic_read_u32(&entry->dbEnabled) == 0)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("vamana background worker unavailable; cannot %s index %u",
						operation, indexRelid),
				 errdetail("The database is not currently enabled for vamana."),
				 errhint("Enable it by updating its row in vamana_databases.")));

	if (entry != NULL)
	{
		uint64		saveStart = pg_atomic_read_u64(&entry->save_started_ts);

		if (VamanaHeartbeatIsStale(pg_atomic_read_u64(&entry->heartbeat_ts),
								   saveStart, GetCurrentTimestamp()))
			ereport(ERROR,
					(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
					 errmsg("vamana background worker unavailable; cannot %s index %u",
							operation, indexRelid),
					 saveStart != 0 ?
					 errdetail("The worker has been saving an index for longer than %d ms.",
							   vamana_worker_startup_timeout_ms) :
					 errdetail("The worker's last heartbeat is older than %d ms.",
							   VAMANA_HEARTBEAT_STALE_MS),
					 errhint("Check the server log for background worker errors; a server restart may be required.")));
	}

	while (total_waited_ms < vamana_worker_startup_timeout_ms)
	{
		long		wait_ms = Min(200, vamana_worker_startup_timeout_ms - total_waited_ms);

		(void) WaitLatch(MyLatch,
						 WL_LATCH_SET | WL_TIMEOUT | WL_POSTMASTER_DEATH,
						 wait_ms,
						 PG_WAIT_EXTENSION);
		ResetLatch(MyLatch);
		CHECK_FOR_INTERRUPTS();

		VamanaWorkerAssertDatabase();

		/*
		 * Re-check dbEnabled every iteration, not just before the loop: a
		 * database disabled after the up-front check but before the wait
		 * completes would otherwise spin the full timeout with no one
		 * noticing, since a pause deliberately keeps the slot reserved (see
		 * F1/F2's design), so nothing else in this loop reacts to it. This
		 * closes that window down to one 200ms tick instead of the full
		 * vamana_worker_startup_timeout_ms.
		 */
		{
			VamanaWorkerShmem *entryNow = VamanaWorkerLookupSlot(MyDatabaseId);

			if (entryNow != NULL && pg_atomic_read_u32(&entryNow->dbEnabled) == 0)
				ereport(ERROR,
						(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						 errmsg("vamana background worker unavailable; cannot %s index %u",
								operation, indexRelid),
						 errdetail("The database is not currently enabled for vamana."),
						 errhint("Enable it by updating its row in vamana_databases.")));
		}

		if (VamanaWorkerFindActiveSlot() != NULL)
			return;

		total_waited_ms += (int) wait_ms;
	}

	ereport(ERROR,
			(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
			 errmsg("vamana background worker unavailable after %d ms; cannot %s index %u",
					total_waited_ms, operation, indexRelid),
			 errhint("Ensure the svs extension is listed in shared_preload_libraries and restart PostgreSQL.")));
}

/*
 * VamanaWorkerPublishPending
 *
 * Publish a fully-populated slot as PENDING and wake the worker, unless the
 * worker has stopped accepting.  The write barrier orders the slot metadata
 * before the accepting load; paired with the full-barrier clear in
 * VamanaWorkerStopAccepting, an enqueue that observes accepting still set is
 * ordered ahead of the drain's final sweep.  Returns false without publishing
 * if intake has closed, leaving the slot EMPTY for the caller to release.
 */
static bool
VamanaWorkerPublishPending(VamanaWorkerShmem *entry, VamanaWorkerSlot *slot)
{
	pg_write_barrier();

	if (pg_atomic_read_u32(&entry->accepting) == 0)
		return false;

	/*
	 * Between observing accepting set and storing PENDING, a concurrent drain
	 * can clear accepting, run its final sweep, and exit — leaving this store to
	 * a departed worker.  The backend's own bounded wait self-cancels the
	 * orphaned slot, so no request is lost.
	 */
	INJECTION_POINT("vamana-enqueue-before-publish", NULL);

	pg_atomic_write_u32(&slot->status, VAMANA_SLOT_PENDING);
	SetLatch(&entry->workerLatch);
	return true;
}

typedef struct ReloadRequest
{
	Oid			indexRelid;
	bool		queueFull;
}			ReloadRequest;

static void
SignalReloadCb(VamanaWorkerShmem *entry, void *ctx)
{
	ReloadRequest *req = (ReloadRequest *) ctx;

	for (int i = 0; i < VAMANA_MAX_RELOAD_QUEUE; i++)
	{
		uint32		expected = 0;

		if (pg_atomic_compare_exchange_u32(
										   &entry->reloadRequests[i].relid,
										   &expected, (uint32) req->indexRelid))
		{
			SetLatch(&entry->workerLatch);
			return;
		}
	}

	/*
	 * Queue full: the dropped OID is unknown, so tell the worker to evict its
	 * whole cache.  Each index then reloads on its next request.  The caller
	 * warns about it once the lock is released.
	 */
	pg_atomic_write_u32(&entry->evict_all, 1);
	SetLatch(&entry->workerLatch);
	req->queueFull = true;
}

/*
 * VamanaWorkerSignalReload
 *
 * Ask the worker to reload the given index (e.g., after an INSERT/REINDEX).
 * Writes the OID into the reload queue and kicks the worker latch.
 * Must NOT use SIGUSR1: that is owned by PostgreSQL's ProcSignal layer.
 *
 * The queue write happens under the header lock (VamanaWorkerWithEntry) so it
 * cannot reach an entry that has since been recycled for another database, which
 * would make that database reload an index it does not have and leave this one
 * serving a stale graph.
 */
void
VamanaWorkerSignalReload(Oid indexRelid)
{
	ReloadRequest req;

	Assert(OidIsValid(indexRelid));

	req.indexRelid = indexRelid;
	req.queueFull = false;

	if (!VamanaWorkerWithEntry(MyDatabaseId, SignalReloadCb, &req))
		return;

	if (req.queueFull)
		ereport(WARNING,
				(errmsg("vamana worker reload queue full for index %u; "
						"worker will evict all cached indexes on next cycle",
						indexRelid)));
}

/*
 * Outcome of VamanaWorkerWaitForSlot.  Search needs to tell ERROR apart from
 * TIMEOUT (it reports each differently); the other submit helpers collapse
 * both into "failed" via VamanaWorkerFinishSubmit.
 */
typedef enum VamanaSlotWaitOutcome
{
	VAMANA_WAIT_DONE,
	VAMANA_WAIT_ERROR,
	VAMANA_WAIT_TIMEOUT,
} VamanaSlotWaitOutcome;

/*
 * VamanaWorkerSavedSince: true if entry's worker was inside an index save on
 * its main loop at any point since `since`: one is in progress now, or one
 * ended after `since`.  The pid check keeps a flag left behind by a worker
 * that died mid-save from extending anyone's wait.
 */
static bool
VamanaWorkerSavedSince(VamanaWorkerShmem *entry, TimestampTz since)
{
	pid_t		pid = entry->workerPid;

	if (pid == 0 || BackendPidGetProc(pid) == NULL)
		return false;

	if (pg_atomic_read_u64(&entry->save_started_ts) != 0)
		return true;
	pg_read_barrier();
	return (TimestampTz) pg_atomic_read_u64(&entry->save_ended_ts) >= since;
}

/*
 * VamanaWorkerWaitForSlot
 *
 * Shared wait-loop used by all backend-side submit helpers.  Owns the
 * backend's slot latch, waits for the worker to write DONE or ERROR, then
 * releases the latch.  Time entry's worker spends inside an index save is
 * bounded by svs.worker_startup_timeout_ms instead of timeout_ms.  The slot
 * is reset to EMPTY before returning; on ERROR or TIMEOUT slot->errorMessage
 * and slot->errorCategory describe the failure.
 */
static VamanaSlotWaitOutcome
VamanaWorkerWaitForSlot(VamanaWorkerShmem *entry, VamanaWorkerSlot *slot,
						int timeout_ms)
{
	uint32		status;

	/*
	 * volatile: assigned inside PG_TRY() and read after PG_END_TRY()
	 * (-Wclobbered).
	 */
	volatile int total_waited_ms = 0;
	volatile int save_waited_ms = 0;
	volatile int waited_ms = 0;
	volatile bool save_bound_hit = false;

	PG_TRY();
	{
		while (true)
		{
			int			rc;
			long		wait_ms;
			TimestampTz tickStart;

			wait_ms = Min(1000, timeout_ms - total_waited_ms);
			if (wait_ms <= 0)
				break;

			tickStart = GetCurrentTimestamp();
			rc = WaitLatch(&slot->latch,
						   WL_LATCH_SET | WL_TIMEOUT | WL_POSTMASTER_DEATH,
						   wait_ms,
						   PG_WAIT_EXTENSION);
			ResetLatch(&slot->latch);

			if (rc & WL_POSTMASTER_DEATH)
				ereport(ERROR, (errmsg("postmaster died")));

			CHECK_FOR_INTERRUPTS();

			status = pg_atomic_read_u32(&slot->status);
			if (status == VAMANA_SLOT_DONE || status == VAMANA_SLOT_ERROR)
				break;

			if (rc & WL_TIMEOUT)
			{
				/*
				 * Time the worker spends inside an index save is not time it
				 * is failing to respond: it serves no request until the save
				 * returns.  Count it against the startup bound instead, and
				 * give the worker the full timeout_ms once the save is done.
				 */
				waited_ms += (int) wait_ms;
				if (VamanaWorkerSavedSince(entry, tickStart))
				{
					save_waited_ms += (int) wait_ms;
					total_waited_ms = 0;
					if (save_waited_ms >= vamana_worker_startup_timeout_ms)
					{
						save_bound_hit = true;
						break;
					}
				}
				else
				{
					total_waited_ms += (int) wait_ms;
					if (total_waited_ms >= timeout_ms)
						break;
				}
			}
		}
	}
	PG_CATCH();
	{
		uint32		expected = VAMANA_SLOT_PENDING;

		pg_atomic_compare_exchange_u32(&slot->status, &expected,
									   VAMANA_SLOT_EMPTY);
		DisownLatch(&slot->latch);
		PG_RE_THROW();
	}
	PG_END_TRY();

	DisownLatch(&slot->latch);

	status = pg_atomic_read_u32(&slot->status);

	if (status == VAMANA_SLOT_DONE)
	{
		pg_read_barrier();
		pg_atomic_write_u32(&slot->status, VAMANA_SLOT_EMPTY);
		return VAMANA_WAIT_DONE;
	}

	if (status == VAMANA_SLOT_ERROR)
	{
		pg_read_barrier();
		pg_atomic_write_u32(&slot->status, VAMANA_SLOT_EMPTY);
		return VAMANA_WAIT_ERROR;
	}

	/* Timeout: try to cancel the pending request. */
	{
		uint32		expected = VAMANA_SLOT_PENDING;

		pg_atomic_compare_exchange_u32(&slot->status, &expected,
									   VAMANA_SLOT_EMPTY);
	}
	if (save_bound_hit)
		snprintf(slot->errorMessage, sizeof(slot->errorMessage),
				 "vamana worker timed out after %d ms waiting for an index save to finish",
				 waited_ms);
	else
		snprintf(slot->errorMessage, sizeof(slot->errorMessage),
				 "vamana worker timed out after %d ms", waited_ms);
	return VAMANA_WAIT_TIMEOUT;
}

/*
 * elevel diverges by path: insert passes ERROR so a failure aborts the
 * statement and never returns; delete/maintenance/load pass WARNING and
 * degrade on the returned false.
 */
static bool
VamanaWorkerFinishSubmit(VamanaWorkerShmem *entry, VamanaWorkerSlot *slot,
						 int timeout_ms, int elevel, const char *verb)
{
	if (VamanaWorkerWaitForSlot(entry, slot, timeout_ms) == VAMANA_WAIT_DONE)
		return true;

	ereport(elevel,
			(errcode(VamanaSlotErrcode(slot->errorCategory)),
			 errmsg("vamana worker %s failed: %s", verb, slot->errorMessage)));
	return false;
}

/*
 * VamanaWorkerClaimSlot
 *
 * Validate that the worker is available, claim this backend's slot, and
 * initialise the latch.  Returns the slot pointer on success, NULL on
 * failure (not available, slot busy).  On success *entry_out receives the
 * serving database's control block, which the caller threads into the slot
 * data accessors and the worker-latch wakeup.
 */
static VamanaWorkerSlot *
VamanaWorkerClaimSlot(Oid indexRelid, VamanaWorkerShmem **entry_out)
{
	VamanaWorkerShmem *entry;
	int			slotIdx;
	VamanaWorkerSlot *slot;
	uint32		status;

	entry = VamanaWorkerFindActiveSlot();
	if (entry == NULL)
		return NULL;

	slotIdx = VAMANA_MY_SLOT_IDX;
	Assert(slotIdx >= 0 && slotIdx < entry->maxSlots);
	slot = &entry->slots[slotIdx];

	status = pg_atomic_read_u32(&slot->status);

	/* Clean up any leftover DONE/ERROR from a previous timed-out request. */
	if (status == VAMANA_SLOT_DONE || status == VAMANA_SLOT_ERROR)
	{
		pg_atomic_write_u32(&slot->status, VAMANA_SLOT_EMPTY);
		status = VAMANA_SLOT_EMPTY;
	}

	if (status != VAMANA_SLOT_EMPTY)
	{
		ereport(WARNING,
				(errmsg("vamana worker slot %d not empty (status=%u), cannot submit",
						slotIdx, status)));
		return NULL;
	}

	slot->indexRelid = indexRelid;
	OwnLatch(&slot->latch);
	ResetLatch(&slot->latch);

	*entry_out = entry;
	return slot;
}

/*
 * VamanaWorkerSubmitSearch
 *
 * Backend-side: write the query into this backend's shared-memory slot,
 * wake the worker, and wait for results.  Returns the number of results
 * written to the results/distances arrays, or -1 on failure/timeout (the
 * caller renders its own "worker unavailable" message for either case).
 */
int
VamanaWorkerSubmitSearch(Oid indexRelid,
						 const float *queryVector,
						 int dimensions, int k, int searchWindowSize,
						 ItemPointer results, float *distances)
{
	VamanaWorkerShmem *entry;
	VamanaWorkerSlot *slot;
	int			slotIdx = VAMANA_MY_SLOT_IDX;
	VamanaSlotWaitOutcome outcome;
	int			nr;

	/*
	 * The result buffer per slot is sized at VAMANA_MAX_SEARCH_WINDOW
	 * entries (see VamanaWorkerShmemSize), so k is capped to that limit to
	 * avoid overrun.
	 */
	if (dimensions <= 0 || dimensions > VAMANA_MAX_DIM || k > VAMANA_MAX_SEARCH_WINDOW)
	{
		ereport(WARNING,
				(errmsg("vamana worker: query dimensions %d or k %d exceed max (%d/%d)",
						dimensions, k, VAMANA_MAX_DIM, VAMANA_MAX_SEARCH_WINDOW)));
		return -1;
	}

	slot = VamanaWorkerClaimSlot(indexRelid, &entry);
	if (slot == NULL)
		return -1;

	memcpy(VamanaWorkerSlotQueryVec(entry, slotIdx), queryVector,
		   dimensions * sizeof(float));
	slot->slotKind = VAMANA_SLOTKIND_SEARCH;
	slot->dimensions = dimensions;
	slot->k = k;
	slot->searchWindowSize = searchWindowSize;

	if (!VamanaWorkerPublishPending(entry, slot))
	{
		DisownLatch(&slot->latch);
		return -1;
	}

	outcome = VamanaWorkerWaitForSlot(entry, slot, vamana_worker_timeout_ms);

	switch (outcome)
	{
		case VAMANA_WAIT_DONE:
			/*
			 * Load-acquire barrier before reading numResults and result
			 * data: ensures we observe all worker writes that happened
			 * before the DONE status store.
			 */
			pg_read_barrier();
			nr = slot->numResults;
			if (nr > 0)
			{
				memcpy(results, VamanaWorkerSlotResults(entry, slotIdx),
					   nr * sizeof(ItemPointerData));
				memcpy(distances, VamanaWorkerSlotDistances(entry, slotIdx),
					   nr * sizeof(float));
			}
			return nr;

		case VAMANA_WAIT_ERROR:
			if (slot->errorHint[0] != '\0')
				ereport(ERROR,
						(errcode(VamanaSlotErrcode(slot->errorCategory)),
						 errmsg("vamana worker error: %s", slot->errorMessage),
						 errhint("%s", slot->errorHint)));
			else
				ereport(ERROR,
						(errcode(VamanaSlotErrcode(slot->errorCategory)),
						 errmsg("vamana worker error: %s", slot->errorMessage)));
			pg_unreachable();

		case VAMANA_WAIT_TIMEOUT:
			ereport(DEBUG1, (errmsg("%s", slot->errorMessage)));
			return -1;
	}

	pg_unreachable();
}

/*
 * VamanaWorkerSubmitInsert
 *
 * Backend-side: ask the worker to call SVSAddPoints for one vector.
 * On success, *externalId_out receives the allocated external ID, and
 * *slotCreated_out reports whether this call was the one that lazily created
 * the index's replication slot (the first INSERT into an empty-table index).
 * Returns true on success, false on error (ereport(ERROR) in the latter case).
 */
bool
VamanaWorkerSubmitInsert(Oid indexRelid, const float *vector,
						 int dimensions, ItemPointer heap_tid,
						 uint64 *externalId_out, bool *slotCreated_out,
						 uint64 *growthBytes_out, uint32 *generation_out)
{
	VamanaWorkerShmem *entry;
	VamanaWorkerSlot *slot;
	int			slotIdx = VAMANA_MY_SLOT_IDX;

	slot = VamanaWorkerClaimSlot(indexRelid, &entry);
	if (slot == NULL)
	{
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("vamana index operations require the vamana background worker"),
				 errhint("Ensure the svs extension is listed in shared_preload_libraries and restart PostgreSQL.")));
	}

	if (dimensions <= 0 || dimensions > VAMANA_MAX_DIM)
	{
		DisownLatch(&slot->latch);
		ereport(ERROR,
				(errmsg("vamana worker: insert vector has %d dimensions, max is %d",
						dimensions, VAMANA_MAX_DIM)));
	}

	memcpy(VamanaWorkerSlotQueryVec(entry, slotIdx), vector,
		   dimensions * sizeof(float));
	slot->dimensions = dimensions;
	ItemPointerCopy(heap_tid, &slot->writeHeapTid);
	slot->slotKind = VAMANA_SLOTKIND_INSERT;

	if (!VamanaWorkerPublishPending(entry, slot))
	{
		DisownLatch(&slot->latch);
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("vamana background worker is shutting down; cannot insert into index %u",
						indexRelid)));
	}

	VamanaWorkerFinishSubmit(entry, slot, vamana_worker_timeout_ms, ERROR, "insert");

	pg_read_barrier();
	*externalId_out = slot->writeExternalId;
	*slotCreated_out = slot->writeSlotCreated;
	*growthBytes_out = slot->writeGrowthBytes;
	*generation_out = slot->writeResidentGeneration;
	return true;
}

/*
 * VamanaWorkerSubmitDelete
 *
 * Backend-side: ask the worker to call SVSDeletePoints for a list of IDs.
 * Returns true on success, false on error (logs a WARNING — vacuum must not
 * throw from the delete path because it is already iterating over a relation).
 */
bool
VamanaWorkerSubmitDelete(Oid indexRelid, const size_t *externalIds, int nIds)
{
	VamanaWorkerShmem *entry;
	VamanaWorkerSlot *slot;
	int			slotIdx = VAMANA_MY_SLOT_IDX;

	if (nIds <= 0)
		return true;

	slot = VamanaWorkerClaimSlot(indexRelid, &entry);
	if (slot == NULL)
		return false;

	/*
	 * Pack external IDs into the query-vector buffer (reused as input for
	 * DELETE).  float[VAMANA_MAX_DIM] = 4*2000 = 8000 bytes; size_t is 8
	 * bytes, so we can hold up to 1000 IDs with natural alignment.
	 *
	 * Callers (vamanabulkdelete, undo_flush_batch) pre-split into batches of
	 * VAMANA_MAX_DELETE_IDS before calling.
	 */
	Assert(nIds <= (int) VAMANA_MAX_DELETE_IDS);

	memcpy(VamanaWorkerSlotQueryVec(entry, slotIdx), externalIds, nIds * sizeof(size_t));

	slot->numResults = nIds;
	slot->slotKind = VAMANA_SLOTKIND_DELETE;

	if (!VamanaWorkerPublishPending(entry, slot))
	{
		DisownLatch(&slot->latch);
		return false;
	}

	return VamanaWorkerFinishSubmit(entry, slot, vamana_worker_timeout_ms, WARNING,
									"delete");
}

/*
 * VamanaWorkerSubmitMaintenance
 *
 * Backend-side: ask the worker to run CONSOLIDATE or COMPACT.
 * Returns true on success, false on error.
 */
bool
VamanaWorkerSubmitMaintenance(Oid indexRelid, uint8 op)
{
	VamanaWorkerShmem *entry;
	VamanaWorkerSlot *slot;

	slot = VamanaWorkerClaimSlot(indexRelid, &entry);
	if (slot == NULL)
		return false;

	slot->slotKind = VAMANA_SLOTKIND_MAINTENANCE;
	slot->maintenanceOp = op;

	if (!VamanaWorkerPublishPending(entry, slot))
	{
		DisownLatch(&slot->latch);
		return false;
	}

	return VamanaWorkerFinishSubmit(entry, slot, vamana_worker_timeout_ms, WARNING,
									"maintenance");
}

/*
 * VamanaWorkerSubmitLoad
 *
 * Backend-side: ask the BGW to load a freshly-serialized index from its save
 * directory into the BGW cache.  Called from vamanabuild after the index has
 * been written to disk and the backend still holds AccessExclusiveLock.
 *
 * All parameters needed to reconstruct the SVSBuildConfig and populate the
 * cache entry are passed through the VamanaLoadParams struct packed into the
 * queryVec buffer, so the BGW never needs to open the index relation.
 *
 * Uses vamana_worker_startup_timeout_ms (not the regular IPC timeout) because
 * loading a large graph from disk can take 30–60 seconds.
 *
 * Returns true on success.  Returns false on failure — the caller logs a
 * WARNING; the index loads on demand on its next request.
 */
bool
VamanaWorkerSubmitLoad(Oid indexRelid,
					   int dimensions, int graph_degree, int alpha,
					   int search_window_size, int build_window_size,
					   int compression_type, int compression_primary,
					   int compression_secondary, int leanvec_dims,
					   int distance_type, int data_type,
					   int numVectors, int tidMappingCapacity,
					   uint64 nextExternalId, int numDeleted,
					   Oid heapRelid, int vectorAttNum,
					   TimestampTz saveGeneration)
{
	VamanaWorkerShmem *entry;
	VamanaWorkerSlot *slot;
	int			slotIdx = VAMANA_MY_SLOT_IDX;
	VamanaLoadParams *params;

	StaticAssertStmt(sizeof(VamanaLoadParams) <= VAMANA_MAX_DIM * sizeof(float),
					 "VamanaLoadParams too large for queryVec buffer");

	slot = VamanaWorkerClaimSlot(indexRelid, &entry);
	if (slot == NULL)
		return false;

	params = (VamanaLoadParams *) VamanaWorkerSlotQueryVec(entry, slotIdx);
	params->dimensions			= dimensions;
	params->graph_degree		= graph_degree;
	params->alpha				= alpha;
	params->search_window_size	= search_window_size;
	params->build_window_size	= build_window_size;
	params->compression_type	= compression_type;
	params->compression_primary	= compression_primary;
	params->compression_secondary = compression_secondary;
	params->leanvec_dims		= leanvec_dims;
	params->distance_type		= distance_type;
	params->data_type			= data_type;
	params->numVectors			= numVectors;
	params->tidMappingCapacity	= tidMappingCapacity;
	params->nextExternalId		= nextExternalId;
	params->numDeleted			= numDeleted;
	params->heapRelid			= heapRelid;
	params->vectorAttNum		= vectorAttNum;
	params->saveGeneration		= saveGeneration;

	slot->slotKind = VAMANA_SLOTKIND_LOAD;

	if (!VamanaWorkerPublishPending(entry, slot))
	{
		DisownLatch(&slot->latch);
		return false;
	}

	return VamanaWorkerFinishSubmit(entry, slot, vamana_worker_startup_timeout_ms,
									WARNING, "load");
}

/*
 * VamanaWorkerSubmitWarmup
 *
 * Ask the worker to make one index resident in its cache.  Carries only the
 * relid: the worker reconstructs everything else through GetOrLoadIndex, whose
 * fast path makes an already-hot index a no-op.  Uses the startup timeout
 * because a cold load off disk can take tens of seconds.
 */
bool
VamanaWorkerSubmitWarmup(Oid indexRelid)
{
	VamanaWorkerShmem *entry;
	VamanaWorkerSlot *slot;

	slot = VamanaWorkerClaimSlot(indexRelid, &entry);
	if (slot == NULL)
		return false;

	slot->slotKind = VAMANA_SLOTKIND_WARMUP;

	if (!VamanaWorkerPublishPending(entry, slot))
	{
		DisownLatch(&slot->latch);
		return false;
	}

	return VamanaWorkerFinishSubmit(entry, slot, vamana_worker_startup_timeout_ms,
									WARNING, "warmup");
}
