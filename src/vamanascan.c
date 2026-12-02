/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: PostgreSQL
 */

/*
 * vamanascan.c
 *
 * Query execution for Vamana index using SVS library.
 */

#include "postgres.h"

#include "vamana.h"
#include "vamana_replication.h"
#include "vamanaworker.h"
#include "svs_wrapper.h"

#include "access/relscan.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "utils/memutils.h"
#include "utils/rel.h"

#include <sys/stat.h>

/*
 * Load SVS index from a previously saved on-disk directory.
 *
 * Reads the metapage to check hasSavedIndex and reconstruct SVSBuildConfig,
 * then calls SVSLoadDynamicIndex.  Returns the loaded handle on success or NULL:
 *  - if no saved file exists (hasSavedIndex == false, or directory absent)
 *  - if loading fails (logs a WARNING and returns NULL so caller can fall back)
 *
 * On success the index is registered in the worker's cache via VamanaCacheIndex.
 */
SVSIndexHandle
LoadIndexFromPages(Relation index)
{
	VamanaMetaPageData meta;
	SVSBuildConfig config;
	SVSIndexHandle svsIndex;
	char		savepath[MAXPGPATH];
	Oid			relid = RelationGetRelid(index);
	ItemPointerData *tidMapping = NULL;
	struct stat st;
	uint32		tidMappingCapacity;
	uint64		nextExternalId;
	uint32		numDeleted;

	VamanaReadMetaPage(index, &meta);

	VamanaValidateMetaCounts(relid, meta.tidMappingCapacity, meta.numVectors,
							 meta.numDeleted, meta.nextExternalId, true);

	if (!meta.hasSavedIndex)
	{
		ereport(DEBUG1,
				(errmsg("vamana index %u: no saved copy on disk, will rebuild", relid)));
		return NULL;
	}

	VamanaGetIndexSavePath(MyDatabaseId, relid, savepath, sizeof(savepath));

	/*
	 * hasSavedIndex may be stale if VamanaInvalidateCache deleted the
	 * directory but could not update the metapage flag (no open relation).
	 * Verify the directory actually exists before attempting a load.
	 */
	if (stat(savepath, &st) != 0 || !S_ISDIR(st.st_mode))
	{
		/*
		 * Clear stale flag so future reads skip the check.  MAIN_FORKNUM is
		 * safe here: temp relations are never serialized to vamana_indexes/,
		 * so this recovery path is unreachable for temp indexes.
		 *
		 * A standby cannot write WAL, and the save directory is plain files
		 * that never replicate, so a replayed flag routinely outlives its
		 * directory there.  The flag belongs to the primary: leave it, and
		 * rebuild from the heap like any other missing saved copy.
		 */
		if (VamanaGetReplayRole()->persists_index)
			VamanaSetHasSavedIndex(index, false, MAIN_FORKNUM);
		ereport(DEBUG1,
				(errmsg("vamana index %u: saved directory absent, will rebuild", relid)));
		return NULL;
	}

	tidMappingCapacity = meta.tidMappingCapacity;
	nextExternalId = meta.nextExternalId;
	numDeleted = meta.numDeleted;

	config = VamanaAssembleBuildConfig(index, (int) meta.numVectors, NULL);
	config.search_num_threads = SvsCurrentSearchGrant();

	ereport(LOG,
			(errmsg("loading vamana index %u", relid),
			 errdetail_log("Path: \"%s\".", savepath)));

	/*
	 * Attempt the load.  Wrap in PG_TRY to convert a load failure into a
	 * WARNING + NULL return so the caller can fall back to rebuilding.
	 */
	PG_TRY();
	{
		svsIndex = SVSLoadDynamicIndex(savepath, &config);
	}
	PG_CATCH();
	{
		FlushErrorState();
		ereport(WARNING,
				(errmsg("vamana index %u: failed to load, will rebuild from table", relid),
				 errdetail_log("Path: \"%s\".", savepath)));

		VamanaDeleteSaveDir(MyDatabaseId, relid);
		return NULL;
	}
	PG_END_TRY();

	if (svsIndex == NULL)
		return NULL;

	/*
	 * The graph/data/config just loaded must come from the same save as the
	 * metapage: a crash between SVSSaveIndex and VamanaMarkIndexSaved can
	 * leave a newer graph beside an older, otherwise-valid TID map and
	 * metapage (or vice versa).  Checked before trusting any of
	 * meta's save-derived fields below.
	 */
	if (!VamanaCheckSaveGeneration(MyDatabaseId, relid, meta.saveGeneration))
	{
		SVSFreeIndex(svsIndex);
		VamanaDeleteSaveDir(MyDatabaseId, relid);
		return NULL;
	}

	/*
	 * Restore the TID mapping from the sidecar file written at save time.
	 * The capacity includes holes for soft-deleted entries.
	 */
	if (tidMappingCapacity > 0)
	{
		tidMapping = (ItemPointerData *) MemoryContextAllocHuge(CurrentMemoryContext,
												(Size) tidMappingCapacity * sizeof(ItemPointerData));

		ereport(LOG,
				(errmsg("vamana index %u: loading TID map for %u vectors (%u slots total)",
						relid, meta.numVectors, tidMappingCapacity)));

		if (!VamanaLoadTidMap(MyDatabaseId, relid, tidMapping, (int) tidMappingCapacity,
							  meta.saveGeneration))
		{
			ereport(WARNING,
					(errmsg("vamana index %u: TID map missing or corrupt, rebuilding",
							relid)));
			SVSFreeIndex(svsIndex);
			pfree(tidMapping);
			VamanaDeleteSaveDir(MyDatabaseId, relid);
			return NULL;
		}

		ereport(LOG,
				(errmsg("vamana index %u: TID map loaded", relid)));
	}

	VamanaCacheIndex(relid, svsIndex,
					 config.dimensions, config.graph_degree,
					 VAMANA_ALPHA_TO_FLOAT(config.alpha),
					 tidMapping, (int) meta.numVectors,
					 (int) tidMappingCapacity,
					 nextExternalId, (int) numDeleted,
					 SVSComputeCapacityHeadroomVectors(&config));

	if (tidMapping)
		pfree(tidMapping);

	ereport(LOG,
			(errmsg("vamana index %u loaded from disk (%u vectors, capacity %u)",
					relid, meta.numVectors, tidMappingCapacity)));

	return svsIndex;
}

/*
 * Begin scan
 */
IndexScanDesc
vamanabeginscan(Relation index, int nkeys, int norderbys)
{
	IndexScanDesc scan;
	VamanaScanOpaque so;
	VamanaOptions *opts;
	int			searchWindowSize;

	scan = RelationGetIndexScan(index, nkeys, norderbys);

	so = (VamanaScanOpaque) palloc0(sizeof(VamanaScanOpaqueData));
	so->typeInfo = VamanaGetTypeInfo(index);
	so->indexRelid = RelationGetRelid(index);	/* Store for cache lookup */
	so->currentResult = 0;
	so->numResults = 0;
	so->results = NULL;
	so->distances = NULL;

	opts = (VamanaOptions *) index->rd_options;
	searchWindowSize = VamanaResolveSearchWindowSize(opts);

	so->searchWindowSize = searchWindowSize;
	/* Return at least search window size candidates instead of hard-capped 10 */
	so->k = searchWindowSize;

	VamanaInitSupport(&so->support, index);

	VamanaWorkerWaitUntilAvailable(RelationGetRelid(index), "scan");
	so->svsIndex = VAMANA_WORKER_HANDLE_SENTINEL;

	scan->opaque = so;

	return scan;
}

/*
 * Rescan - prepare for new scan
 */
void
vamanarescan(IndexScanDesc scan, ScanKey keys, int nkeys,
			 ScanKey orderbys, int norderbys)
{
	VamanaScanOpaque so = (VamanaScanOpaque) scan->opaque;

	/* Extract query vector from orderbys */
	if (norderbys > 0 && so->svsIndex)
	{
		float	   *queryFloats;
		int			queryDim;
		int			k = Max(so->k, 1);

		so->queryValue = orderbys[0].sk_argument;

		if (DatumGetPointer(so->queryValue) == NULL)
		{
			/* NULL query - return no results */
			so->numResults = 0;
			so->currentResult = 0;
			return;
		}

		queryFloats = VamanaDatumToFloats(so->typeInfo, so->queryValue,
										  &queryDim, "search");

		/* Defense-in-depth: PostgreSQL's type system normally prevents this. */
		if (queryDim != TupleDescAttr(scan->indexRelation->rd_att, 0)->atttypmod)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("vector dimension %d does not match index dimension %d",
							queryDim, TupleDescAttr(scan->indexRelation->rd_att, 0)->atttypmod)));

		if (so->results)
			pfree(so->results);
		if (so->distances)
			pfree(so->distances);

		so->results = palloc(k * sizeof(ItemPointerData));
		so->distances = palloc(k * sizeof(float));

		if (so->svsIndex == VAMANA_WORKER_HANDLE_SENTINEL)
		{
			/*
			 * Worker mode: submit the search request to the background worker
			 * via shared-memory IPC and wait for results.
			 */
			so->numResults = VamanaWorkerSubmitSearch(
													  so->indexRelid,
													  queryFloats,
													  queryDim,
													  k,
													  so->searchWindowSize,
													  so->results,
													  so->distances);

			if (so->numResults < 0)
				ereport(ERROR,
						(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						 errmsg("vamana background worker unavailable after waiting up to %d ms; cannot scan index %u",
								vamana_worker_timeout_ms, so->indexRelid),
						 errhint("Ensure the svs extension is listed in shared_preload_libraries and restart PostgreSQL.")));
		}

		pfree(queryFloats);

		so->currentResult = 0;
	}
}

/*
 * Get next tuple from scan
 */
bool
vamanagettuple(IndexScanDesc scan, ScanDirection dir)
{
	VamanaScanOpaque so = (VamanaScanOpaque) scan->opaque;

	/*
	 * A scan with no ORDER BY key has no query vector, so there is nothing
	 * to search for. vamanacostestimate makes this path look infinitely
	 * expensive, which keeps the planner from ever choosing it; this is a
	 * defense-in-depth guard against reaching here some other way. Error
	 * rather than silently returning zero rows, matching HNSW/IVFFlat.
	 */
	if (scan->orderByData == NULL)
		elog(ERROR, "cannot scan vamana index without order");

	/* Handle backward scan (not supported) */
	if (ScanDirectionIsBackward(dir))
		elog(ERROR, "vamana index does not support backward scan");

	if (so->currentResult >= so->numResults)
		return false;

	scan->xs_heaptid = so->results[so->currentResult];
	scan->xs_recheck = false;	/* no heap tuple recheck needed */
	scan->xs_recheckorderby = false;

	/*
	 * Note: We do NOT set xs_orderbyvals - PostgreSQL's executor handles
	 * distance calculation automatically for ORDER BY with distance
	 * operators. This is the same pattern used by HNSW and IVFFlat indexes.
	 */

	so->currentResult++;

	return true;
}

/*
 * End scan
 */
void
vamanaendscan(IndexScanDesc scan)
{
	VamanaScanOpaque so = (VamanaScanOpaque) scan->opaque;

	if (so->results)
	{
		pfree(so->results);
		so->results = NULL;
	}
	if (so->distances)
	{
		pfree(so->distances);
		so->distances = NULL;
	}

	pfree(so);
}
