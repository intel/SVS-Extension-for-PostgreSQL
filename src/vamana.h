/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: PostgreSQL
 */

#ifndef VAMANA_H
#define VAMANA_H

#include "postgres.h"

#include "access/genam.h"
#include "access/xlogdefs.h"
#include "utils/hsearch.h"
#include "nodes/execnodes.h"
#include "nodes/pathnodes.h"
#include "optimizer/optimizer.h"
#include "utils/memutils.h"
#include "utils/sampling.h"
#include "utils/timestamp.h"
#include "halfvec.h"
#include "vector.h"
#include "svs_vector_buffer.h"
#include "svs_wrapper.h"

/*
 * Chosen in the preprocessor: Max() trips bugprone-branch-clone when both
 * limits are equal.
 */
#if HALFVEC_MAX_DIM > VECTOR_MAX_DIM
#define VAMANA_MAX_DIM HALFVEC_MAX_DIM
#else
#define VAMANA_MAX_DIM VECTOR_MAX_DIM
#endif

/* Support functions */
#define VAMANA_DISTANCE_PROC 1
#define VAMANA_NORM_PROC 2
#define VAMANA_TYPE_INFO_PROC 3

/* The only strategy any shipped opclass uses; amstrategies = 0, so this is
 * not enforced by DDL and vamanavalidate checks for it explicitly. */
#define VAMANA_ORDER_STRATEGY 1

#define VAMANA_MAGIC_NUMBER 0xA954A955
#define VAMANA_PAGE_ID	0xFF91

/* Preserved page numbers */
#define VAMANA_METAPAGE_BLKNO	0
#define VAMANA_HEAD_BLKNO		1	/* first data page */

/* Vamana parameters */
#define VAMANA_DEFAULT_GRAPH_DEGREE		64
#define VAMANA_MIN_GRAPH_DEGREE			16
#define VAMANA_MAX_GRAPH_DEGREE			256
#define VAMANA_DEFAULT_ALPHA			(-1)  /* -1 = use SVS library default */
#define VAMANA_MIN_ALPHA				(-1)
#define VAMANA_MAX_ALPHA				200 /* 2.0 * 100 */
#define VAMANA_DEFAULT_BUILD_WINDOW		(-1)  /* -1 = 2 * graph_degree */
#define VAMANA_MIN_BUILD_WINDOW			(-1)
#define VAMANA_MAX_BUILD_WINDOW			1000
#define VAMANA_DEFAULT_SEARCH_WINDOW	100
#define VAMANA_MIN_SEARCH_WINDOW		10
#define VAMANA_MAX_SEARCH_WINDOW		10000
#define VAMANA_DEFAULT_USE_SEARCH_HISTORY	true
#define VAMANA_DEFAULT_UNDO_LOG_MAX_ENTRIES	1048576
#define VAMANA_MIN_UNDO_LOG_MAX_ENTRIES		16
#define VAMANA_MAX_UNDO_LOG_MAX_ENTRIES		16777216

/*
 * Ceiling on tidMappingCapacity (and the other metapage counters) accepted
 * from an on-disk metapage or a load-slot IPC payload. Every downstream
 * consumer casts these counters to int, so INT_MAX is the point past which
 * they are already mishandled; the StaticAssertDecl next to this struct's
 * definition proves the resulting allocation still fits MaxAllocHugeSize.
 */
#define VAMANA_MAX_TID_MAPPING_CAPACITY		INT_MAX

/* Compression types (internal representation) */
#define VAMANA_COMPRESSION_NONE			0
#define VAMANA_COMPRESSION_LEANVEC		1
#define VAMANA_COMPRESSION_LVQ			2
#define VAMANA_DEFAULT_COMPRESSION_TYPE	VAMANA_COMPRESSION_NONE

/* Compression type string values */
#define VAMANA_COMPRESSION_TYPE_NONE_STR		"none"
#define VAMANA_COMPRESSION_TYPE_LEANVEC_STR		"leanvec"
#define VAMANA_COMPRESSION_TYPE_LVQ_STR			"lvq"
#define VAMANA_DEFAULT_COMPRESSION_TYPE_STR		VAMANA_COMPRESSION_TYPE_NONE_STR

/* Quantization data types shared by LeanVec and LVQ (map to SVS data types) */
#define VAMANA_LEANVEC_UINT4			4
#define VAMANA_LEANVEC_INT4				(-4)
#define VAMANA_LEANVEC_UINT8			8
#define VAMANA_LEANVEC_INT8				(-8)

/*
 * LVQ-only compression_secondary value: no residual.  Maps to
 * SVS_DATA_TYPE_VOID, which SVS reads as zero residual bits.  LeanVec has no
 * such mode, so this value is rejected for compression_type = leanvec.
 */
#define VAMANA_COMPRESSION_NO_RESIDUAL	0

/* Centralized Vamana constants */
#define VAMANA_DEFAULT_BUILD_WINDOW_MULTIPLIER	2
#define VAMANA_BUILD_WINDOW_FROM_DEGREE(degree)	((degree) * VAMANA_DEFAULT_BUILD_WINDOW_MULTIPLIER)
#define VAMANA_ALPHA_SCALE						100.0
#define VAMANA_ALPHA_TO_FLOAT(a)				((float)(a) / VAMANA_ALPHA_SCALE)
#define VAMANA_PROGRESS_INTERVAL				100000	/* emit LOG every N tuples during long heap scans */
#define VAMANA_COST_SCALING_FACTOR				0.8		/* empirically tuned index cost multiplier */
#define VAMANA_LEANVEC_DEFAULT_DIM_DIVISOR		2

/*
 * (4, 8) is the only quantization pair SVS compiles for both LeanVec and LVQ,
 * so it is the default for both: naming compression_type alone is enough to
 * get a working index under either scheme.
 */
#define VAMANA_DEFAULT_COMPRESSION_PRIMARY		VAMANA_LEANVEC_UINT4
#define VAMANA_DEFAULT_COMPRESSION_SECONDARY	VAMANA_LEANVEC_UINT8
#define VAMANA_DEFAULT_LEANVEC_DIMS			(-1)	/* -1 = dimensions / 2 */
#define VAMANA_MIN_LEANVEC_DIMS				(-1)
#define VAMANA_MAX_LEANVEC_DIMS				VAMANA_MAX_DIM

/* Build phases */
/* PROGRESS_CREATEIDX_SUBPHASE_INITIALIZE is 1 */
#define PROGRESS_VAMANA_PHASE_LOAD		2

/* Variables */
extern int	vamana_search_window_size;
extern int	vamana_search_num_threads;
extern int	vamana_compact_threshold_pct;
extern int	svs_max_search_threads_per_db;
extern int	svs_max_total_search_threads;
extern int	vamana_undo_log_max_entries;

/* Checkpoint and replication slot GUCs */
extern int	vamana_checkpoint_debounce_window;
extern int	vamana_checkpoint_max_interval;
extern int	vamana_checkpoint_min_ops;
extern int	vamana_max_slot_wal_size_mb;
extern int	vamana_checkpoint_operations;
extern int	vamana_checkpoint_interval;
extern int	vamana_shutdown_drain_budget_ms;
extern int	vamana_worker_stop_timeout_ms;

/* Vamana index options */
typedef struct VamanaOptions 
{
	int32		vl_len_;		/* varlena header (do not touch directly!) */
	int			graph_degree;	/* R parameter (max degree) */
	int			alpha;			/* α for pruning (scaled by 100) */
	int			build_window_size;	/* Build window size (L parameter) */
	int			search_window_size;	/* Search window size for build and query */
	bool		use_search_history;	/* Maintain visited set during search */
	int			compression_type;	/* Compression type: 0=none, 1=leanvec, 2=lvq */
	int			compression_primary;	/* Primary quantization (4, 8, or negative for signed) */
	int			compression_secondary;	/* LeanVec secondary / LVQ residual (0 = none) */
	int			leanvec_dims;		/* LeanVec dimensions (-1 = dimensions/2; unused by LVQ) */
}			VamanaOptions;

/* Search window size: the svs.search_window_size GUC. The reloption is not currently used (the GUC minimum of 10 means it always applies). */
extern int VamanaResolveSearchWindowSize(const VamanaOptions *opts);

/*
 * Per-indexed-type properties.  elementSize is the width of one element in
 * the on-disk datum, which is what decides how far a datum read may go;
 * dataType is the element format SVS stores internally.  The two differ in
 * kind: the SVS C API only ever accepts float32 arrays, so a halfvec datum is
 * widened to float on the way in and stored back down as float16.
 */
typedef struct VamanaTypeInfo
{
	Size		elementSize;	/* bytes per element in the datum */
	SVSDType	dataType;		/* SVS storage element type */
	Datum		(*normalize) (PG_FUNCTION_ARGS);
	void		(*checkValue) (Pointer v);
}			VamanaTypeInfo;

typedef struct VamanaSupport
{
	FmgrInfo   *procinfo;
	FmgrInfo   *normprocinfo;
	Oid			collation;
}			VamanaSupport;

typedef struct VamanaBuildState
{
	/* Info */
	Relation	heap;
	Relation	index;
	IndexInfo  *indexInfo;
	ForkNumber	forkNum;
	const		VamanaTypeInfo *typeInfo;

	/* Settings */
	int			dimensions;
	int			graph_degree;
	int			alpha;
	int			build_window_size;
	int			search_window_size;
	bool		use_search_history;
	int			compression_type;
	int			compression_primary;
	int			compression_secondary;
	int			leanvec_dims;
	SVSDistanceType	distance_type;	/* Distance metric for index */

	/* Statistics */
	double		indtuples;
	double		reltuples;

	/* Support functions */
	VamanaSupport support;

	/* Vector accumulation buffer (for batch build) */
	SvsVectorBuffer vectors;
	ItemPointerData *tidBuffer; /* Parallel to vectors; grown in lockstep */
	int64		tidBufferCapacity;

	/* Memory */
	MemoryContext buildCtx;
	MemoryContext tmpCtx;
}			VamanaBuildState;

typedef struct VamanaMetaPageData
{
	uint32		magicNumber;
	uint32		dimensions;
	uint16		graph_degree;
	int16		alpha;
	uint8		compression_type;	/* 0=none, 1=leanvec, 2=lvq */
	int8		compression_primary;	/* primary quantization (signed for type encoding) */
	int8		compression_secondary;	/* LeanVec secondary / LVQ residual (0 = none) */
	int32		leanvec_dims;	/* LeanVec reduced dimensions (unused unless compression_type=leanvec) */
	int32		build_window_size;	/* Raw reloption value at build time; <= 0 means "2 * graph_degree" */
	bool		use_search_history;
	BlockNumber indexDataBlkno; /* Start of SVS index data */
	Size		indexDataSize;	/* Size in bytes */
	uint32		numVectors;
	bool		hasSavedIndex;	/* true if a serialized copy exists on disk */
	uint64		nextExternalId; /* next ID to assign on insert (authoritative) */
	uint32		numDeleted;		/* soft-deleted entries not yet compacted */
	uint32		tidMappingCapacity; /* allocated slots in tidMapping (>= numVectors) */

	/*
	 * Stamped with the same value written to the save directory's generation
	 * marker and to the TID-map header at the start of the save that produced
	 * this metapage state (see VamanaSaveIndexToDisk).  A crash partway through
	 * a save leaves this field, the marker, and/or the TID map disagreeing;
	 * VamanaCheckSaveGeneration and VamanaLoadTidMap's own check reject that
	 * mismatch instead of serving a torn generation.
	 */
	TimestampTz saveGeneration;
}			VamanaMetaPageData;

typedef VamanaMetaPageData * VamanaMetaPage;

StaticAssertDecl(offsetof(VamanaMetaPageData, dimensions) == 4,
				 "VamanaMetaPageData.dimensions offset changed, on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, graph_degree) == 8,
				 "VamanaMetaPageData.graph_degree offset changed, on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, alpha) == 10,
				 "VamanaMetaPageData.alpha offset changed, on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, compression_type) == 12,
				 "VamanaMetaPageData.compression_type offset changed, on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, compression_primary) == 13,
				 "VamanaMetaPageData.compression_primary offset changed, on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, compression_secondary) == 14,
				 "VamanaMetaPageData.compression_secondary offset changed, on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, leanvec_dims) == 16,
				 "VamanaMetaPageData.leanvec_dims offset changed — on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, build_window_size) == 20,
				 "VamanaMetaPageData.build_window_size offset changed — on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, use_search_history) == 24,
				 "VamanaMetaPageData.use_search_history offset changed — on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, nextExternalId) == 48,
				 "VamanaMetaPageData.nextExternalId offset changed — on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, numDeleted) == 56,
				 "VamanaMetaPageData.numDeleted offset changed — on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, tidMappingCapacity) == 60,
				 "VamanaMetaPageData.tidMappingCapacity offset changed — on-disk compatibility broken");
StaticAssertDecl(offsetof(VamanaMetaPageData, saveGeneration) == 64,
				 "VamanaMetaPageData.saveGeneration offset changed, on-disk compatibility broken");
StaticAssertDecl(sizeof(VamanaMetaPageData) == 72,
				 "VamanaMetaPageData size changed — update readers/writers");

StaticAssertDecl((uint64) VAMANA_MAX_TID_MAPPING_CAPACITY * sizeof(ItemPointerData) <= MaxAllocHugeSize,
				 "VAMANA_MAX_TID_MAPPING_CAPACITY * sizeof(ItemPointerData) exceeds MaxAllocHugeSize");

typedef struct VamanaPageOpaqueData
{
	BlockNumber nextblkno;
	uint16		unused;
	uint16		page_id;		/* for identification of Vamana indexes */
}			VamanaPageOpaqueData;

typedef VamanaPageOpaqueData * VamanaPageOpaque;

/*
 * Full definition in vamana_replication.h.
 * VamanaIndexCache holds a pointer so this header stays free of replication
 * internals.
 */
struct VamanaReplicationSlot;

/* Background worker's per-process index cache (not shared memory) */
typedef struct VamanaIndexCache
{
	SVSIndexHandle svsIndex;	/* Cached SVS index */
	Oid			indexRelid;		/* Relation OID */
	bool		isValid;		/* Is cache valid? */
	int			dimensions;		/* Vector dimensions */
	int			graph_degree;	/* Graph degree parameter */
	float		alpha;			/* Alpha parameter */
	MemoryContext memCtx;		/* Memory context for cache */
	ItemPointerData *tidMapping; /* Maps external IDs to PostgreSQL TIDs */
	int			numVectors;		/* Live vector count (excludes soft-deleted) */
	bool		needsSave;		/* true after in-memory rebuild, cleared on save */
	int			tidMappingCapacity; /* allocated slots in tidMapping */
	uint64		nextExternalId; /* local mirror of metapage nextExternalId */
	int			numDeleted;		/* soft-deleted entries not yet compacted */
	uint64		residentBytes;	/* exact bytes accounted at load; what unload must subtract */

	/* Replication slot and WAL replay state */
	struct VamanaReplicationSlot *replicationSlot;
	XLogRecPtr	lastReplayLsn;
	XLogRecPtr	lastReplayWalEnd;
	Oid			heapRelid;			/* heap relation OID (for replay decoder) */
	int			vectorAttNum;		/* 0-based heap attribute number of the vector column */

	/*
	 * Indexed column's type properties.  WAL replay reads heap datums with no
	 * index relation open, so it cannot call VamanaGetTypeInfo; carry the
	 * answer here, alongside vectorAttNum, from where the index is opened.
	 */
	const		VamanaTypeInfo *typeInfo;
	HTAB	   *tidToExternalId;	/* TID → externalId reverse lookup; NULL until first populate */

	/*
	 * Earliest time the main loop may next call VamanaReplicationActivateSlotBounded
	 * for this index; 0 = no earlier attempt yet.  Every call rescans from
	 * restart_lsn regardless of whether the last one made progress, so nothing
	 * paces retries except this: without it, a dispatch loop kept busy by a
	 * backlog of unrelated write requests would call it on every one of
	 * thousands of iterations a second, which is a spin in every sense that
	 * matters even though no single call blocks.
	 */
	TimestampTz nextSnapshotActivateAttempt;

	/*
	 * Zero-progress backoff for this index's own fast-forward catch-up slice
	 * (VamanaReplicationCatchUpSlot, scheduled by VamanaWorkerCatchUpSlots).
	 * 0 = eligible now / no active backoff.  A slice that exhausts its
	 * budget without moving restart_lsn doubles catchUpBackoffMs (capped at
	 * 60000) and sets nextCatchUpAttempt accordingly; any progress resets
	 * both to 0.  Without this, a long-open transaction or a running-xacts
	 * gap bigger than one slice would spend the worker's whole catch-up
	 * share on this one index forever.
	 */
	TimestampTz nextCatchUpAttempt;
	int			catchUpBackoffMs;

	/* Checkpoint debounce state */
	int64		opsSinceCheckpoint;
	TimestampTz lastWriteTime;		/* updated on every write slot; 0 = no writes yet */
	TimestampTz lastCheckpointTime;	/* 0 = treat as infinite elapsed */
	bool		checkpointInProgress;

	/*
	 * Last search-thread count actually applied to svsIndex via
	 * SVSSetIndexSearchThreads.  0 = never applied.  SVSSetIndexSearchThreads
	 * tears down and rebuilds the whole SVS thread pool on every call, so
	 * VamanaWorkerRunBatch checks this before calling it again.
	 */
	int			searchThreadsApplied;
}			VamanaIndexCache;

typedef struct VamanaScanOpaqueData
{
	const		VamanaTypeInfo *typeInfo;
	Oid			indexRelid;		/* Index relation OID for cache lookup */
	SVSIndexHandle svsIndex;	/* Cached SVS index */
	Datum		queryValue;
	int			k;
	int			searchWindowSize;

	/* Result management */
	ItemPointer results;
	float	   *distances;
	int			numResults;
	int			currentResult;

	/* Support functions */
	VamanaSupport support;
}			VamanaScanOpaqueData;

typedef VamanaScanOpaqueData * VamanaScanOpaque;

#define VamanaPageGetOpaque(page)	((VamanaPageOpaque) PageGetSpecialPointer(page))
#define VamanaPageGetMeta(page)		((VamanaMetaPageData *) PageGetContents(page))

/* Methods */
int			VamanaGetGraphDegree(Relation index);
FmgrInfo   *VamanaOptionalProcInfo(Relation index, uint16 procnum);
void		VamanaInitSupport(VamanaSupport * support, Relation index);
Buffer		VamanaNewBuffer(Relation index, ForkNumber forkNum);
void		VamanaInitPage(Buffer buf, Page page);
void		VamanaInit(void);
const		VamanaTypeInfo *VamanaGetTypeInfo(Relation index);
const		VamanaTypeInfo *VamanaGetTypeInfoForBuild(Relation index);
const		VamanaTypeInfo *VamanaGetTypeInfoForDataType(SVSDType dataType);
void		VamanaReadMetaPage(Relation index, VamanaMetaPageData *meta);
bool		VamanaCompressionConfigIsValid(int compression_type, int compression_primary,
										   int compression_secondary);
bool		VamanaCompressionValueIsValid(int value);
void		VamanaValidateMetaCounts(Oid relid, uint32 tidMappingCapacity,
									  uint32 numVectors, uint32 numDeleted,
									  uint64 nextExternalId,
									  bool checkResidencyBudget);
void		VamanaUpdateMetaPage(Relation index, BlockNumber indexDataBlkno, Size indexDataSize, uint32 numVectors, ForkNumber forkNum);
void		VamanaSetHasSavedIndex(Relation index, bool hasSavedIndex, ForkNumber forkNum);
bytea	   *vamanaoptions(Datum reloptions, bool validate);
void		vamanacostestimate(PlannerInfo *root, IndexPath *path, double loop_count,
							   Cost *indexStartupCost, Cost *indexTotalCost,
							   Selectivity *indexSelectivity, double *indexCorrelation,
							   double *indexPages);
char	   *vamanabuildphasename(int64 phaseNum);
bool		vamanavalidate(Oid opclassoid);

/* Distance metric helper */
SVSDistanceType VamanaGetDistanceMetric(Relation index);
bool		VamanaOrderOperatorMatchesMetric(Oid opfamilyoid, Oid inputTypeOid, SVSDistanceType metric);

/* On-disk serialization helpers */
void		VamanaGetIndexSavePath(Oid dboid, Oid relid, char *buf, size_t bufsz);
void		VamanaEnsureSaveDir(Oid dboid, Oid relid);
void		VamanaDeleteSaveDir(Oid dboid, Oid relid);
void		VamanaSaveIndexToDisk(Relation index, SVSIndexHandle svsIndex, ForkNumber forkNum,
								  const VamanaIndexCache *meta, bool volatile *compactedOut);
bool		VamanaLoadTidMap(Oid dboid, Oid relid, ItemPointerData *tidMapping, int tidMappingCapacity,
							 TimestampTz expectedSaveGeneration);
void		VamanaSaveTidMapAtomically(Oid dboid, Oid relid, ItemPointerData *tidMapping, int count,
										TimestampTz saveGeneration);
bool		VamanaCheckSaveGeneration(Oid dboid, Oid relid, TimestampTz expectedSaveGeneration);
void		VamanaInstallObjectAccessHook(void);
void		VamanaValidateVectorData(const float *data, int dim, const char *context);
float	   *VamanaDatumToFloats(const VamanaTypeInfo *typeInfo, Datum datum,
								int *dim, const char *context);

/* Dynamic index support */
void		VamanaWriteMetaPageDynamic(Relation index, uint64 nextExternalId,
									   uint32 numVectors, uint32 numDeleted,
									   uint32 tidMappingCapacity, ForkNumber forkNum);

/* Cache management */
void		VamanaCacheIndex(Oid indexRelid, SVSIndexHandle svsIndex, int dimensions,
							 int graph_degree, float alpha, ItemPointerData * tidMapping,
							 int numVectors, int tidMappingCapacity,
							 uint64 nextExternalId, int numDeleted,
							 uint64 capacityHeadroomVectors);
SVSIndexHandle VamanaGetCachedIndex(Oid indexRelid, bool *needsRebuild);
VamanaIndexCache *VamanaGetCache(Oid indexRelid);
void		VamanaCacheForgetExternalId(VamanaIndexCache *cache, size_t externalId);
void		VamanaInvalidateCache(Oid indexRelid);
void		VamanaEvictCacheEntry(Oid indexRelid);
void		VamanaForceHeapRebuild(Oid indexRelid);
void		VamanaEvictAllCacheEntries(void);
List	   *VamanaGetAllCachedRelids(void);
void		VamanaWorkerRefreshSearchScratchCosts(void);
void		VamanaWorkerEnsureSearchScratchCostComputed(Oid relid);
void		VamanaRefreshIndexSearchScratchCost(Relation indexRel, Oid relid,
												 VamanaIndexCache *cache);
void		VamanaSeedSearchScratchCostFromConfig(Oid relid, const SVSBuildConfig *config,
												   bool useSearchHistory);
SVSBuildConfig VamanaAssembleBuildConfig(Relation indexRel, int numVectors,
										  bool *useSearchHistory);
uint64		VamanaRefreshIndexCapacityHeadroom(Relation indexRel, int numVectors);
void		VamanaCacheSetNeedsSave(Oid indexRelid, bool flag);
bool		VamanaCacheGetNeedsSave(Oid indexRelid);
SVSIndexHandle VamanaRebuildFromTable(Relation index);

/*
 * Load a previously saved SVS index from disk.  Defined in vamanascan.c.
 * Returns the loaded handle on success, NULL if no saved copy exists or
 * loading fails (caller may then fall back to VamanaRebuildFromTable).
 */
SVSIndexHandle LoadIndexFromPages(Relation index);

/* Index access methods */
IndexBuildResult *vamanabuild(Relation heap, Relation index, IndexInfo *indexInfo);
void		vamanabuildempty(Relation index);
bool		vamanainsert(Relation index, Datum *values, bool *isnull, ItemPointer heap_tid, Relation heap, IndexUniqueCheck checkUnique
#if PG_VERSION_NUM >= 140000
						 ,bool indexUnchanged
#endif
						 ,IndexInfo *indexInfo
);
IndexBulkDeleteResult *vamanabulkdelete(IndexVacuumInfo *info, IndexBulkDeleteResult *stats, IndexBulkDeleteCallback callback, void *callback_state);
IndexBulkDeleteResult *vamanavacuumcleanup(IndexVacuumInfo *info, IndexBulkDeleteResult *stats);
IndexScanDesc vamanabeginscan(Relation index, int nkeys, int norderbys);
void		vamanarescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys);
bool		vamanagettuple(IndexScanDesc scan, ScanDirection dir);
void		vamanaendscan(IndexScanDesc scan);

#endif
