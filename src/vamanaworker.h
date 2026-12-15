/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: PostgreSQL
 */

#ifndef VAMANA_WORKER_H
#define VAMANA_WORKER_H

#include "postgres.h"

#include "datatype/timestamp.h"
#include "nodes/pg_list.h"
#include "port/atomics.h"
#include "storage/condition_variable.h"
#include "storage/latch.h"
#include "storage/lwlock.h"
#include "storage/itemptr.h"

#include "svs_memory.h"

/* Forward declaration so we can use SVSIndexHandle without pulling all of svs_wrapper.h */
#ifndef SVS_WRAPPER_H
typedef void *SVSIndexHandle;
#endif

/* -----------------------------------------------------------------------
 * Slot status constants
 * ----------------------------------------------------------------------- */
#define VAMANA_SLOT_EMPTY      0
#define VAMANA_SLOT_PENDING    1
#define VAMANA_SLOT_PROCESSING 2
#define VAMANA_SLOT_DONE       3
#define VAMANA_SLOT_ERROR      4

/* -----------------------------------------------------------------------
 * Slot error category codes
 *
 * Set by the BGW in slot->errorCategory on VAMANA_SLOT_ERROR.
 * Mapped back to a PG errcode by the backend in VamanaWorkerSubmitSearch.
 * ----------------------------------------------------------------------- */
#define VAMANA_ERR_NONE         0
#define VAMANA_ERR_OOM          1	/* ERRCODE_OUT_OF_MEMORY */
#define VAMANA_ERR_DATA         2	/* ERRCODE_DATA_EXCEPTION (dim mismatch etc.) */
#define VAMANA_ERR_IO           3	/* ERRCODE_IO_ERROR */
#define VAMANA_ERR_INTERNAL     4	/* ERRCODE_INTERNAL_ERROR */
#define VAMANA_ERR_UNSUPPORTED  5	/* ERRCODE_FEATURE_NOT_SUPPORTED */

/* -----------------------------------------------------------------------
 * Slot kind: what operation this slot carries
 * ----------------------------------------------------------------------- */
#define VAMANA_SLOTKIND_SEARCH      0
#define VAMANA_SLOTKIND_INSERT      1
#define VAMANA_SLOTKIND_DELETE      2
#define VAMANA_SLOTKIND_MAINTENANCE 3	/* consolidate / compact */
#define VAMANA_SLOTKIND_LOAD        4	/* load index from save dir into BGW cache */
#define VAMANA_SLOTKIND_WARMUP      5	/* force an index resident in the BGW cache on demand */

/* Maintenance sub-operations (valid when slotKind == VAMANA_SLOTKIND_MAINTENANCE) */
#define VAMANA_MAINTENANCE_CONSOLIDATE 0
#define VAMANA_MAINTENANCE_COMPACT     1

/* -----------------------------------------------------------------------
 * Build-request status constants
 * ----------------------------------------------------------------------- */
#define SVS_BUILD_REQUEST_PENDING 0
#define SVS_BUILD_REQUEST_GRANTED 1

/*
 * Maximum number of external IDs that fit in one delete slot submission.
 * The query-vector buffer (float[2000]) is reused to carry size_t IDs:
 * (2000 * 4) / 8 = 1000.
 */
#define VAMANA_MAX_DELETE_IDS  1000

/*
 * Maximum number of concurrent reload-OID entries that can be queued by
 * backends before the worker drains them.  If the queue is full the worker
 * latch is still kicked so no reload is silently lost.
 */
#define VAMANA_MAX_RELOAD_QUEUE  16

/*
 * Maximum number of orphaned-slot drops that can be waiting for the worker at
 * once.  Each entry is one index whose slot the dropping backend found held by
 * the worker; the worker drains them within one cycle, so more than a handful
 * in flight means a whole transaction's worth of DROP INDEXes landed during a
 * single long replay pass.
 */
#define VAMANA_MAX_SLOT_DROP_QUEUE  16

/*
 * Maximum number of Vamana indexes that can be live in one database.
 * Determines the size of the per-index LWLock array in shared memory.
 */
#define VAMANA_MAX_INDEXES 64

/*
 * Maximum number of concurrent build-thread requests (one per CREATE INDEX
 * in flight) a single database can have pending against the launcher at
 * once.  A request that finds no free slot fails the same way a request
 * that times out waiting for a grant does: the DDL errors out rather than
 * proceeding uncoordinated.
 */
#define SVS_MAX_PENDING_BUILDS 8

/*
 * Bound on concurrently pending insert-batch reservations per database:
 * one batch in flight at a time per backend, worst case every backend
 * writing at once. Mirrors SVS_MAX_PENDING_BUILDS's fixed-array idiom for
 * "concurrent per-backend requests against one database".
 */
#define SVS_MAX_PENDING_INSERT_RESERVATIONS 64

/* Heartbeat is written every ~1 s. Three missed beats means the worker is hung. */
#define VAMANA_HEARTBEAT_STALE_MS  3000

/*
 * Sentinel placed in VamanaScanOpaqueData.svsIndex when the backend is in
 * worker mode.  Non-NULL so the existing `if (so->svsIndex)` guard in
 * vamanarescan() passes, but it is never dereferenced inside the backend.
 */
#define VAMANA_WORKER_HANDLE_SENTINEL  ((SVSIndexHandle)(intptr_t)1)

/* -----------------------------------------------------------------------
 * Shared-memory structures
 * ----------------------------------------------------------------------- */

/*
 * Per-backend slot, indexed by MyBackendId - 1.
 *
 * Variable-length data (query vector, result TIDs, distances) lives in
 * three separate arrays that immediately follow the slot-header array in
 * the shared-memory region; use VamanaWorkerSlotQueryVec() etc. to access
 * them.
 */
typedef struct VamanaWorkerSlot
{
	pg_atomic_uint32 status;		/* EMPTY / PENDING / PROCESSING / DONE / ERROR */
	Oid				indexRelid;		/* index OID for this request */
	int				dimensions;		/* query vector length (SEARCH) or insert dims */
	int				k;				/* neighbors requested (SEARCH) */
	int				searchWindowSize;
	int				numResults;		/* results written by worker (SEARCH / DELETE count) */
	char			errorMessage[512]; /* set on VAMANA_SLOT_ERROR */
	char			errorHint[256]; /* optional; empty if the error has no hint */
	uint8			errorCategory;	/* VAMANA_ERR_* set by BGW on VAMANA_SLOT_ERROR */
	Latch			latch;			/* InitSharedLatch'd; backend owns while waiting */

	/* Write-path fields (slotKind != VAMANA_SLOTKIND_SEARCH) */
	uint8			slotKind;		/* VAMANA_SLOTKIND_* */
	uint8			maintenanceOp;	/* VAMANA_MAINTENANCE_* (MAINTENANCE only) */

	/*
	 * INSERT: backend writes heap_tid here; worker writes the allocated
	 * externalId back into writeExternalId on success.
	 * DELETE: backend writes count of IDs into numResults before PENDING,
	 *         then IDs into the results buffer (reused for input).
	 */
	ItemPointerData writeHeapTid;	/* heap TID for INSERT */
	uint64			writeExternalId; /* allocated external ID returned to backend */
	bool			writeSlotCreated; /* INSERT lazily created the index's replication slot */

	/*
	 * INSERT only: how many bytes this apply grew the index's raw measured
	 * size by (0 on the empty-table first-insert build path, which must
	 * never be refunded on abort), and which residentGeneration the growth
	 * was measured against. The backend carries both into its undo log via
	 * VamanaUndoAppend, for SvsMemoryCreditAbortedInserts to use if this
	 * insert is later rolled back. See SvsMemoryReanchorInsert.
	 */
	uint64			writeGrowthBytes;
	uint32			writeResidentGeneration;
} VamanaWorkerSlot;

/*
 * Per-index reload request.  Backend writes the OID; worker reads and
 * clears it via compare-exchange.  relid == 0 means empty.
 */
typedef struct VamanaWorkerReloadRequest
{
	pg_atomic_uint32 relid;
} VamanaWorkerReloadRequest;

/*
 * One pending build-thread request against this database, keyed by the
 * requesting backend's PID.  pid == 0 marks a free entry, claimed by a
 * backend via compare-exchange; the crash backstop reaps an entry whose pid
 * is no longer a live backend.
 *
 * requested/granted are plain fields, not atomics: the writer sets them
 * before publishing readiness through status (pg_write_barrier then
 * pg_atomic_write_u32), and a reader pairs a pg_read_barrier with its read
 * of status before trusting them -- the same protocol VamanaWorkerSlot uses.
 */
typedef struct SvsBuildRequest
{
	pg_atomic_uint32 pid;
	pg_atomic_uint32 status;	/* SVS_BUILD_REQUEST_* */
	int32			requested;	/* threads asked for */
	int32			granted;	/* threads granted; valid once status == GRANTED */
} SvsBuildRequest;

/*
 * Per-index orphaned-slot drop request.  Backend writes the OID of an index it
 * has finished dropping but whose replication slot the worker was holding;
 * worker reads and clears it the same way as a reload request.  relid == 0
 * means empty.
 */
typedef struct VamanaWorkerSlotDropRequest
{
	pg_atomic_uint32 relid;
} VamanaWorkerSlotDropRequest;

/*
 * Per-index reader/writer lock entry.  LW_SHARED for searches; LW_EXCLUSIVE
 * for writes (INSERT, DELETE, CONSOLIDATE, COMPACT, ADOPT).  Keyed by a
 * stable slot index assigned when the BGW first loads each index.
 */
typedef struct VamanaIndexLockSlot
{
	pg_atomic_uint32 relid;			/* index OID occupying this slot, 0 = free */
	LWLock			lock;			/* the actual r/w lock */
} VamanaIndexLockSlot;

/*
 * Launcher-owned crash-backoff state for one database, written only by the
 * launcher under the shmem header LWLock.  Kept in shmem, not launcher-local
 * memory, so the failure count survives a launcher restart; otherwise a
 * crash-looping database would be respawned immediately on every launcher
 * bounce.
 */
typedef struct VamanaLauncherBackoff
{
	TimestampTz	last_attempt_time;		/* when the launcher last (re)spawned */
	uint32		consecutive_failures;	/* crashes since the last recovery */
} VamanaLauncherBackoff;

/*
 * Per-database control block.
 *
 * One entry per database served by a worker, held in the fixed-size
 * VamanaWorkerShmemHeader array below.  `dbOid == InvalidOid` marks a free
 * entry; `workerPid == 0` marks an entry that is reserved (or whose worker
 * crashed) but has no live worker process.  These two states are distinct:
 * "no entry for this database" versus "entry exists, worker not up".
 *
 * The per-backend request slots, and their query-vector/result-TID/distance
 * buffers, are not embedded here: each is variable-length (scaled by
 * MaxBackends), and a struct containing one cannot itself be made fixed-size.
 * They live in a separate shared-memory allocation reached through `slots`;
 * use VamanaWorkerSlotQueryVec() etc. to locate the buffers that follow
 * slots[maxSlots] in that allocation.
 */
typedef struct VamanaWorkerShmem
{
	Oid				dbOid;			/* database this worker serves; InvalidOid = free */

	/*
	 * Bumped under the header lock by both VamanaWorkerReserveSlot and
	 * VamanaWorkerReleaseSlot, every time either changes dbOid.  Lets a
	 * caller that cached this entry's pointer across an unlocked interval
	 * (PublishCpuGrants) detect a release-and-reserve that recycled the
	 * slot for another database in the meantime, even in the (currently
	 * impossible, but not API-guaranteed) case where the new occupant has
	 * the same dbOid as the old one.
	 */
	uint32			generation;

	pid_t			workerPid;		/* 0 = no live worker for this entry */
	Latch			workerLatch;	/* InitSharedLatch'd; worker owns this */

	/* Intake gate: 1 while accepting requests, cleared with a full barrier at drain. */
	pg_atomic_uint32 accepting;

	VamanaWorkerReloadRequest reloadRequests[VAMANA_MAX_RELOAD_QUEUE];

	/*
	 * Set to 1 by a backend when reloadRequests[] is full.  The worker
	 * responds by evicting all cached indexes on its next cycle; each reloads
	 * on demand.
	 */
	pg_atomic_uint32 evict_all;

	/*
	 * Orphaned-slot handoff.  A backend that has committed a DROP INDEX but
	 * found the worker holding that index's replication slot leaves the OID
	 * here; the worker drops the slot on its next cycle, where it holds no slot
	 * of its own and so cannot lose the race.  Deliberately not cleared when a
	 * worker restarts -- only when the entry is released -- so a worker crash
	 * between the handoff and the drop does not leak the slot.
	 */
	VamanaWorkerSlotDropRequest pendingSlotDrops[VAMANA_MAX_SLOT_DROP_QUEUE];

	/* Updated each BGW loop iteration; backends check for hung worker. */
	pg_atomic_uint64 heartbeat_ts;	/* TimestampTz stored as uint64 */

	/*
	 * Start time of the index save the worker's main loop is inside right now
	 * (TimestampTz stored as uint64), or 0.  The loop neither serves requests
	 * nor refreshes heartbeat_ts until the save returns, so this is what lets
	 * a backend tell a worker busy saving from a hung one.
	 */
	pg_atomic_uint64 save_started_ts;
	/* End time of the most recent such save, or 0 if none yet. */
	pg_atomic_uint64 save_ended_ts;

	/*
	 * Mirrors this database's current vamana_databases.enabled, published by
	 * the launcher every reconcile pass.  A backend waiting for a worker
	 * needs this to tell "disabled, no replacement is ever coming" apart
	 * from "enabled, a replacement just hasn't published its pid yet" --
	 * heartbeat staleness alone cannot make that distinction, since a
	 * deliberately-stopped worker's heartbeat is cleared (0, not stale)
	 * regardless of which of the two is true.  Defaults to 1 (true) on
	 * reservation and release, since a slot is only ever reserved for a
	 * database that is enabled or about to be.
	 */
	pg_atomic_uint32 dbEnabled;

	/*
	 * Launcher-to-worker deliberate-stop signal, for a worker this launcher
	 * process holds no BackgroundWorkerHandle for (one it inherited live
	 * across its own restart): a handle-based TerminateBackgroundWorker is
	 * not available for that case, but this shared control block always is.
	 * The worker checks this every loop iteration alongside worker_got_sigterm
	 * and, on seeing it set, drains and stops exactly as it would for a
	 * SIGTERM.  Reset to 0 by the worker itself at startup, since a stale 1
	 * in a reused block would otherwise stop the next worker before it ever
	 * serves a request.
	 */
	pg_atomic_uint32 stopRequested;

	/*
	 * The restart_generation this control block's current worker instance is
	 * serving, mirrored into shared memory (rather than kept only in the
	 * launcher-local ledger) so a launcher that inherited this worker live
	 * across its own restart can still tell a stale instance from a current
	 * one.  Written by the launcher at spawn/respawn time, alongside the
	 * ledger's own restart_state.serviced_generation; never written by the
	 * worker.  Meaningless while dbOid == InvalidOid.
	 */
	int64		servicedRestartGeneration;

	/*
	 * Live Vamana indexes in this database.  Maintained with plain atomics
	 * (no array-wide lock) by the backend performing CREATE/DROP INDEX; read
	 * by the DELETE guard and the pg_stat_vamana_worker view.
	 */
	pg_atomic_uint32 indexCount;

	/*
	 * CPU governance, published by the launcher's reconcile pass
	 * (SvsComputeCpuGrants).  desired is this database's unconstrained
	 * request; granted/reserved are the pool-arbitrated grant this database's
	 * worker must hold.  The worker never computes a grant, only applies one.
	 */
	pg_atomic_uint32 desiredSearchThreads;
	pg_atomic_uint32 grantedSearchThreads;
	pg_atomic_uint32 reservedSearchThreads;

	/*
	 * Slots the worker actually holds after calling SvsSlotSetResize with
	 * grantedSearchThreads as the target.  Can be less than grantedSearchThreads
	 * when max_parallel_workers or the max_worker_processes slot array is
	 * exhausted.  Zeroed by VamanaWorkerClearDeadEntry once a worker's death is
	 * confirmed, so it never outlives the worker that registered it.
	 */
	pg_atomic_uint32 registeredSearchSlots;

	SvsBuildRequest buildRequests[SVS_MAX_PENDING_BUILDS];

	int				maxSlots;

	/* Launcher-owned; see VamanaLauncherBackoff. */
	VamanaLauncherBackoff backoff;

	/*
	 * Per-index r/w locks.  Up to VAMANA_MAX_INDEXES concurrent live indexes.
	 * Searches acquire LW_SHARED; all writes acquire LW_EXCLUSIVE.
	 * The BGW allocates a slot (CAS relid 0 → relid) on first access and
	 * releases it (write 0) on DROP.
	 */
	VamanaIndexLockSlot indexLocks[VAMANA_MAX_INDEXES];

	/*
	 * SVS memory governance (svs_memory.c owns every read and write of the
	 * fields below; see that module's header for the accounting contract).
	 */

	/* Admitted residency budget in bytes; 0 = not yet admitted. */
	uint64		residencyBudget;

	/* Exact resident bytes plus every live residency-affecting reservation. */
	uint64		residencyBytesCommitted;

	/* In-progress build peaks, this database's contribution to the build axis. */
	uint64		buildBytesCommitted;

	/*
	 * Monotonic counter stamping which measured graph each reservation
	 * currently holds; see SvsMemReservation.residentGeneration. Bumped
	 * only by SvsMemoryReconcileLoad and a successful SvsMemoryConfirmBuild,
	 * never by SvsMemoryResetDatabaseAccounting -- a released slot's next
	 * occupant must not collide with a generation an in-flight undo entry
	 * might still cite.
	 */
	uint32		nextResidentGeneration;

	/*
	 * Live sum of this database's currently-dispatched search batches'
	 * scratch cost. Its own atomic, never memLock: it must not contend with
	 * a build gate or a load reconcile.
	 */
	pg_atomic_uint64 searchScratchBytesInFlight;

	/* Guards residencyBudget, residencyBytesCommitted, buildBytesCommitted,
	 * nextResidentGeneration, reservations, and insertReservations as one
	 * check-then-add unit. */
	LWLock			memLock;

	/*
	 * Build/residency reservations, keyed by relid. Bounded by
	 * VAMANA_MAX_INDEXES, the same ceiling indexLocks already enforces on
	 * concurrent live indexes per database.
	 */
	SvsMemReservation reservations[VAMANA_MAX_INDEXES];

	/* Pending insert-batch reservations; several can share a relid. */
	SvsMemInsertReservation insertReservations[SVS_MAX_PENDING_INSERT_RESERVATIONS];

	/*
	 * Per-database override materialized by the launcher at slot
	 * reservation, from vamana_databases.residency_memory /
	 * .search_work_mem. 0 = unset, resolve to the default GUC instead.
	 */
	int				residencyMemoryMbOverride;
	int				searchWorkMemMbOverride;

	VamanaWorkerSlot *slots;		/* array of maxSlots entries; see above */
} VamanaWorkerShmem;

/*
 * Fixed-size array of per-database control blocks.
 *
 * Sized once at postmaster start from max_vamana_databases and never
 * reallocated, so an entry's address is stable for the postmaster's
 * lifetime.  `lock` serialises entry (de)reservation: shared mode to look
 * up an entry by dbOid, exclusive mode to claim or release one (which is
 * what changes numActive).  Per-entry hot fields (indexCount, slot status)
 * are plain atomics and do not take this lock.
 */
typedef struct VamanaWorkerShmemHeader
{
	LWLock		   *lock;			/* array-wide reservation lock */
	int				numSlots;		/* capacity == max_vamana_databases */
	int				numActive;		/* entries with a valid dbOid (under lock) */

	/*
	 * Set true, once, by the launcher after it has reserved a slot for every
	 * enabled database in its startup scan.  Until then a database's absence
	 * from slots[] is indistinguishable from "scan not yet run", so callers
	 * must not treat "no slot" as authoritative for "not configured".  Reset
	 * to false only by a postmaster restart (shmem re-init), never by a
	 * launcher restart.  Guarded by lock.
	 */
	bool			initialScanDone;

	/*
	 * The launcher's current PID, published so any backend can wake it
	 * directly (SvsKickLauncher) without going through NOTIFY -- which only
	 * delivers post-commit, too late for a backend that is mid-transaction
	 * waiting on a build grant.  0 = no launcher running right now; a stale
	 * PID from a dead launcher is indistinguishable from that to a reader,
	 * since SvsWakeBackend no-ops on a PID that is no longer a live backend.
	 */
	pid_t			launcherPid;

	/*
	 * Cluster-wide roll-up of every admitted database's residency budget
	 * (not live usage -- residency is admitted at config time against this
	 * sum, see SvsMemoryAdmitDatabase) and every database's in-progress
	 * build peaks. Guarded by lock; each per-database delta is folded in
	 * only after that database's own memLock section has already committed
	 * it, memLock always acquired first.
	 */
	uint64			totalResidencyCommittedGlobal;
	uint64			totalBuildCommittedGlobal;

	/*
	 * Broadcast after totalBuildCommittedGlobal drops, so a backend waiting
	 * in SvsMemoryReserveBuild for build memory rechecks the ceiling instead
	 * of polling it.
	 */
	ConditionVariable buildMemoryReleasedCV;

	/*
	 * Cluster-wide last LSN and timestamp at which any vamana worker called
	 * LogStandbySnapshot to keep future running-xacts gaps small for every
	 * primary's catch-up slices (VamanaReplicationMaybeEmitRunningXactsStride).
	 * CAS-claimed on lastRunningXactsLsn so N database workers crossing the
	 * stride at once cost one LogStandbySnapshot call, not N.
	 */
	pg_atomic_uint64 lastRunningXactsLsn;
	pg_atomic_uint64 lastRunningXactsEmitTs;	/* TimestampTz stored as uint64 */

	VamanaWorkerShmem slots[FLEXIBLE_ARRAY_MEMBER];
} VamanaWorkerShmemHeader;

extern int	 max_vamana_databases;
extern int	 vamana_worker_timeout_ms;
extern int	 vamana_worker_startup_timeout_ms;
extern int	 vamana_worker_restart_time;
extern int	 vamana_worker_restart_backoff;
extern int	 vamana_max_batch_size;
extern char *vamana_launcher_database;

extern VamanaWorkerShmem *VamanaWorkerShmemPtr;

Size	VamanaWorkerShmemSize(void);
void	VamanaWorkerShmemStartup(void);		/* shmem_startup_hook */
void	VamanaWorkerInstallHooks(void);		/* installs shmem hooks; called from _PG_init */

/* vamanaworkershmem.c: per-database control-block lookup and reservation */

/*
 * Resolve dbOid's control block, or NULL if the database has no slot reserved.
 *
 * Read-only, and stale by the time it returns: the header lock is released
 * before the pointer is handed back.  The pointer stays valid — the array is
 * never reallocated — but it stops being a promise about *which* database the
 * entry serves, because a release and re-reserve can hand that array position to
 * another database.  So this answers "is a slot reserved, and roughly what does
 * it say", for callers whose worst case is one stale answer that the next pass
 * corrects.
 *
 * Never write through this pointer: the write can land on another database's
 * entry, which no atomic prevents.  Use VamanaWorkerWithEntry, which keeps the
 * lock held across the mutation, or a snapshot accessor for a read whose result
 * decides something irreversible (VamanaWorkerIndexCountSnapshot,
 * VamanaWorkerBackoffSnapshot).
 *
 * Two callers legitimately keep using the pointer: the worker's own
 * VamanaWorkerShmemPtr, whose entry is only released once the launcher has
 * confirmed the worker stopped, and the backend IPC claim path, whose request
 * spans a wake-up and a wait that no lock can be held across.
 *
 * One caller used to write through it without re-checking: the launcher's
 * CPU-grant pass (PublishCpuGrants), which caches entries across
 * SvsComputeCpuGrants and writes the grants afterwards.  It now re-verifies
 * dbOid and generation under the header lock immediately before each write
 * (VamanaWorkerLookupSlotGeneration below), closing the window without
 * holding the header lock across SvsWakeBackend, which reaches ProcArrayLock
 * and would otherwise create a lock-ordering hazard against the callback
 * contract below.
 */
VamanaWorkerShmem *VamanaWorkerLookupSlot(Oid dbOid);
VamanaWorkerShmem *VamanaWorkerLookupSlotGeneration(Oid dbOid, uint32 *generation);
VamanaWorkerShmem *VamanaWorkerReserveSlot(Oid dbOid, bool *created);
void	VamanaWorkerReleaseSlot(Oid dbOid);
void	VamanaWorkerClearDeadEntry(Oid dbOid);

/*
 * The header control block itself, exposed so svs_memory.c can take its
 * lock to roll a per-database delta into totalResidencyCommittedGlobal /
 * totalBuildCommittedGlobal -- the same raw-struct-plus-caller-managed-lock
 * idiom every other VamanaWorkerShmem consumer already uses.
 */
VamanaWorkerShmemHeader *VamanaWorkerHeader(void);

/*
 * Mutate dbOid's control block with the header lock held for the whole
 * callback, so the entry cannot be recycled between being found and being
 * written to.  Returns false if no slot is reserved for dbOid.
 *
 * The callback must write only through the entry's atomics, must not take the
 * header lock again (it is not recursive) or any other LWLock — in particular
 * nothing reaching VamanaWorkerEntryIsLive, which takes ProcArrayLock — must do
 * no unbounded work, and must not ereport above DEBUG.  Report a condition by
 * handing it back through ctx and raising it after this returns.
 *
 * Distinct from VamanaReservedEntryCb below, whose contract is read-only.
 */
typedef void (*VamanaEntryMutatorCb) (VamanaWorkerShmem *entry, void *ctx);
bool	VamanaWorkerWithEntry(Oid dbOid, VamanaEntryMutatorCb cb, void *ctx);

/*
 * Read and clear the slot drops still queued for dbOid, up to max, returning
 * the count.  Must be called before releasing the entry: the release discards
 * the queue, and each relid is the only remaining name for a slot whose index
 * is gone.  Size relids with VAMANA_MAX_SLOT_DROP_QUEUE.
 */
int		VamanaWorkerTakePendingSlotDrops(Oid dbOid, Oid *relids, int max);

void	VamanaWorkerQueueIndexCountDelta(Oid dbOid, int delta);

/*
 * Copy dbOid's live-index count into *count; false (and *count = 0) when no slot
 * is reserved.  Read under the header lock, so the number belongs to dbOid and
 * not to whichever database may since have taken that array position — the
 * BEFORE DELETE guard on vamana_databases reads a zero as permission to remove
 * the row.  The value itself is a snapshot and may be out of date by the time the
 * caller acts on it.
 */
bool	VamanaWorkerIndexCountSnapshot(Oid dbOid, uint32 *count);

/*
 * vamanaworkershmem.c: cross-process wake, generalized over any target
 * backend by PID.  SvsKickLauncher is the specialization every non-launcher
 * caller wants; SvsWakeBackend also serves the launcher's own reply to a
 * build request (Svs prefix: extension-wide mechanism, not vamana-specific).
 */
void	SvsWakeBackend(pid_t pid);
void	SvsSetLauncherPid(pid_t pid);
void	SvsKickLauncher(void);

/*
 * Iterate every reserved control block under one LW_SHARED pass, invoking cb
 * per entry while the header lock is held.  The callback is shmem-generic — it
 * receives a locked reserved entry and its own ctx, and does its copy-out
 * before the lock drops; the shmem layer never learns any consumer's DTO.
 *
 * entry is not const: reading its presentation atomics (heartbeat_ts,
 * indexCount, per-slot status) goes through pg_atomic_read_*, which take a
 * non-const volatile pointer.  The callback must still treat it as read-only.
 */
typedef void (*VamanaReservedEntryCb) (VamanaWorkerShmem *entry, void *ctx);
void	VamanaWorkerForEachReserved(VamanaReservedEntryCb cb, void *ctx);

/*
 * vamanaworkershmem.c: launcher-owned memory-governance override
 * materialization (header lock). No-op if dbOid has no reserved entry yet;
 * the next reconcile after it reserves one retries.
 */
void	VamanaWorkerSetMemoryOverrides(Oid dbOid, int residencyMemoryMbOverride,
									   int searchWorkMemMbOverride);

/* See the field's own comment on VamanaWorkerShmem for what this is for. */
void	VamanaWorkerSetServicedRestartGeneration(Oid dbOid, int64 generation);

/* vamanaworkershmem.c: launcher-owned crash-backoff state (header lock) */
bool	VamanaWorkerBackoffSnapshot(Oid dbOid, VamanaLauncherBackoff *out);
void	VamanaWorkerBackoffStampAttempt(Oid dbOid, TimestampTz now);
void	VamanaWorkerBackoffRecordDeath(Oid dbOid, bool recovered);
void	VamanaWorkerBackoffClear(Oid dbOid);

/*
 * Lock-free backoff predicate for callers that already hold the header lock
 * (the stats hydration pass): true iff the worker has unrecovered crashes and
 * is in the launcher's respawn-backoff regime.  Reads entry->backoff directly;
 * distinct from the lock-acquiring VamanaWorkerBackoffSnapshot, which would
 * re-enter the non-recursive header LWLock if called under it.
 */
bool	VamanaWorkerIsBackingOff(const VamanaWorkerShmem *entry);

/* vamanaworkershmem.c: launcher initial-scan publication (header lock) */
void	VamanaWorkerSetInitialScanDone(void);
bool	VamanaWorkerInitialScanDone(void);

/* vamanaworkershmem.c: true iff every slot is occupied (capacity exhausted). */
bool	VamanaWorkerSlotsExhausted(void);

/* vamanaworkershmem.c: number of per-database control-block slots. */
int		VamanaWorkerSlotCapacity(void);

/* vamanaworkershmem.c: this database's published search-thread grant. Worker-only. */
int		SvsCurrentSearchGrant(void);

/* vamanaworker.c: resolved by name from svs_cpu_slots.c; see SvsSlotOwnerAliveFn. */
PGDLLEXPORT bool SvsSlotOwnerIsAlive(Oid dbOid, pid_t ownerPid);

/* vamanaworkershmem.c */
LWLock *VamanaGetIndexLock(VamanaWorkerShmem *entry, Oid relid);
uint8	VamanaCategorizeSQLState(int sqlerrcode);
int		VamanaSlotErrcode(uint8 category);
void	VamanaWorkerFailSlot(VamanaWorkerSlot *slot, const char *message, const char *hint,
							uint8 category);

/* vamanaworker.c */
extern bool vamana_eviction_suppressed;

/*
 * True when the error currently being handled is the query-cancel raised by the
 * SIGTERM handler.  Recovery handlers that self-heal decode failures call this
 * from their PG_CATCH to decline a shutdown cancel, which is not a decode
 * failure and must reach the drain owner in VamanaWorkerMain.  Only meaningful
 * inside an error handler; keys on the errcode, not just the flag, so a genuine
 * decode error raised during the drain still self-heals.
 */
bool	VamanaShutdownCancelPending(void);

/*
 * Pure staleness kernel over a raw heartbeat, the raw start time of the index
 * save in progress (0 if none) and a reference clock; shared by the live
 * entry-path check and the snapshot-path worker-state classifier.
 */
bool		VamanaHeartbeatIsStale(uint64 rawHb, uint64 rawSaveStart, TimestampTz now);

/*
 * Counter-maintenance policy: is indexCount kept current on this node?  Derived
 * from the node fact (VamanaNodeIsPrimary) but named separately, so a future
 * primary-side pause of maintenance cannot silently mislabel worker_state.
 * Gates the startup seed, the zero-index log-once, and the SRF's standby NULL.
 */
bool	VamanaIndexCountIsMaintained(void);

/* Primary-only: seed indexCount to the live count in the worker startup txn. */
void	VamanaWorkerSeedIndexCount(void);

/* vamanaworkerindex.c */

/*
 * Enumerates every vamana index in the current database, one c.oid per row.
 * Shared by the standby loader and svs_teardown_database() so the definition
 * of "a vamana index" stays in one place.  Joins pg_am so the AM oid is not
 * hardcoded.
 */
#define VAMANA_ENUM_INDEXES_IN_DB_SQL \
	"SELECT c.oid " \
	"FROM pg_catalog.pg_class c " \
	"JOIN pg_catalog.pg_am a ON a.oid = c.relam " \
	"WHERE a.amname = 'vamana' AND c.relkind = 'i'"

/*
 * SPI kernel over VAMANA_ENUM_INDEXES_IN_DB_SQL: connect, execute, collect,
 * finish.  Returns a palloc'd List of index relid Oids (NIL if none).
 * Precondition: caller holds an open transaction with a pushed snapshot
 * (asserted); the wrapper owns the SPI session, not the transaction.  Callers
 * reduce as their grain needs: the standby loader loads each relid, the startup
 * seed counts them.
 */
List   *VamanaWorkerEnumerateIndexes(void);

/* VamanaWorkerEnumerateIndexes wrapped in its own transaction. */
List   *VamanaWorkerEnumerateAllIndexes(void);

/*
 * propagateResidencyRefusal: when true, a residency-budget refusal
 * (ERRCODE_OUT_OF_MEMORY) is re-thrown instead of returning NULL. The
 * caller's own transaction, snapshot, and any suppression guard are not
 * unwound by the throw -- only the internal relation lock is released
 * either way. Pass false unless the caller needs the refusal to reach its
 * client (search dispatch, explicit warmup); everyone else wants the
 * existing "NULL means try again later" contract.
 */
SVSIndexHandle VamanaWorkerGetOrLoadIndex(Oid relid, bool *loadedFromDisk,
										  bool propagateResidencyRefusal);
SVSIndexHandle VamanaWorkerEnsureIndexCurrent(Oid relid, bool propagateResidencyRefusal);
void	VamanaWorkerResetStaleSlots(void);

/*
 * Returns the error from the most recent VamanaWorkerGetOrLoadIndex() call
 * that failed with an ereport-able error, or false if that call returned
 * NULL for some other reason (for example, a DDL lock skip). Valid only
 * immediately after such a call returns NULL, before any other load is
 * attempted.
 */
bool	VamanaWorkerGetLastLoadError(int *sqlerrcode, const char **message,
									const char **hint);

/* Converges a standby's cache onto targetRelids; returns true once every relid has a live slot. */
bool	VamanaReconcileStandbyCache(List *targetRelids,
									void (*activateSlot) (Oid relid));

/* vamanaworkersearch.c */
void	VamanaWorkerDispatchBatch(int *slotIdxs, int n);

/* vamanaworkerwrite.c */
void	VamanaWorkerProcessWriteSlot(int slotIdx);
void	VamanaWorkerProcessLoadSlot(int slotIdx);
void	VamanaWorkerProcessWarmupSlot(int slotIdx);

/* Worker entry point.
 * PG 18 replaced pg_attribute_noreturn() with pg_noreturn (placed before
 * the return type, no parentheses).  PG 13–17 use pg_attribute_noreturn(). */
#if PG_VERSION_NUM >= 180000
PGDLLEXPORT pg_noreturn void VamanaWorkerMain(Datum main_arg);
#else
PGDLLEXPORT void	VamanaWorkerMain(Datum main_arg) pg_attribute_noreturn();
#endif

int		VamanaWorkerSubmitSearch(Oid indexRelid,
								 const float *queryVector,
								 int dimensions, int k, int searchWindowSize,
								 ItemPointer results, float *distances);
bool	VamanaWorkerSubmitInsert(Oid indexRelid, const float *vector,
								 int dimensions, ItemPointer heap_tid,
								 uint64 *externalId_out, bool *slotCreated_out,
								 uint64 *growthBytes_out, uint32 *generation_out);
bool	VamanaWorkerSubmitDelete(Oid indexRelid,
								 const size_t *externalIds, int nIds);
bool	VamanaWorkerSubmitMaintenance(Oid indexRelid, uint8 op);
bool	VamanaWorkerSubmitLoad(Oid indexRelid,
							   int dimensions, int graph_degree, int alpha,
							   int search_window_size, int build_window_size,
							   int compression_type, int compression_primary,
							   int compression_secondary, int leanvec_dims,
							   int distance_type, int data_type,
							   int numVectors, int tidMappingCapacity,
							   uint64 nextExternalId, int numDeleted,
							   Oid heapRelid, int vectorAttNum,
							   TimestampTz saveGeneration);
bool	VamanaWorkerSubmitWarmup(Oid indexRelid);

void	VamanaReleaseIndexLock(VamanaWorkerShmem *entry, Oid relid);
void	VamanaWorkerSignalReload(Oid indexRelid);

/*
 * Hand a dropped index's still-held replication slot to dbOid's worker.
 * Returns false if there is no worker entry or the handoff queue is full, in
 * which case the slot is left for the caller to report.
 */
bool	VamanaWorkerRequestSlotDrop(Oid dbOid, Oid indexRelid);
VamanaWorkerShmem *VamanaWorkerFindActiveSlot(void);
bool	VamanaWorkerEntryIsLive(VamanaWorkerShmem *entry);
bool	VamanaWorkerIsAvailable(void);
void	VamanaWorkerAssertDatabase(void);
void	VamanaWorkerWaitUntilAvailable(Oid indexRelid, const char *operation);

float		  *VamanaWorkerSlotQueryVec(VamanaWorkerShmem *entry, int slotIdx);
ItemPointer	   VamanaWorkerSlotResults(VamanaWorkerShmem *entry, int slotIdx);
float		  *VamanaWorkerSlotDistances(VamanaWorkerShmem *entry, int slotIdx);

/*
 * Parameters for VAMANA_SLOTKIND_LOAD, packed into the queryVec buffer.
 *
 * The backend fills this before setting the slot PENDING; the BGW reads it
 * inside VamanaWorkerProcessLoadSlot to load the index from its save directory
 * without opening the index relation (which the backend holds AEL on).
 *
 * Size check: sizeof(VamanaLoadParams) must fit in float[VAMANA_MAX_DIM].
 * float[2000] = 8000 bytes; this struct is ~72 bytes — well within budget.
 */
typedef struct VamanaLoadParams
{
	int			dimensions;
	int			graph_degree;
	int			alpha;				/* int-encoded; convert with VAMANA_ALPHA_TO_FLOAT */
	int			search_window_size;
	int			build_window_size;
	int			compression_type;
	int			compression_primary;
	int			compression_secondary;
	int			leanvec_dims;
	int			distance_type;		/* cast to SVSDistanceType in the BGW */
	int			data_type;			/* cast to SVSDType; must match the build's */
	int			numVectors;
	int			tidMappingCapacity;
	uint64		nextExternalId;
	int			numDeleted;
	Oid			heapRelid;			/* heap relation OID (for replay decoder) */
	int			vectorAttNum;		/* 0-based heap attribute number of the vector column */
	TimestampTz saveGeneration;	/* metapage's stamp; checked against the save directory's own marker */
} VamanaLoadParams;

#endif							/* VAMANA_WORKER_H */
