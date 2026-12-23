/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: PostgreSQL
 */

#ifndef SVS_WRAPPER_H
#define SVS_WRAPPER_H

#include "postgres.h"
#include "access/htup.h"
#include "storage/itemptr.h"

/*
 * Trusted-caller buffer-sizing contracts
 *
 * Functions in this header pass raw pointers to the SVS C API. The SVS library
 * does not bounds-check these buffers; callers MUST satisfy the sizing
 * invariants below. Violation causes out-of-bounds reads/writes in the
 * background worker address space.
 *
 * Input buffers:
 *   SVSSearch(query, dimensions, ...)
 *       query: dimensions * sizeof(float) bytes.
 *
 *   SVSBatchSearch(queryData, numQueries, dimensions, ...)
 *       queryData: numQueries * dimensions * sizeof(float) bytes.
 *
 *   SVSAddPoints(points, ids, num_vectors)
 *       points: num_vectors * index's fixed dimensionality * sizeof(float)
 *               bytes. dimensions is not a parameter here; it was fixed
 *               when the index was built.
 *       ids:    num_vectors * sizeof(size_t) bytes.
 *
 *   SVSBuildDynamicIndex(builder, data, ids, num_vectors, graph_degree, dimensions, ...)
 *       data: num_vectors * dimensions * sizeof(float) bytes, where dimensions
 *             is the caller-supplied parameter (not inferred from builder).
 *       ids:  num_vectors * sizeof(size_t) bytes.
 *
 *   SVSDeletePoints(ids, num_ids)
 *       ids: num_ids * sizeof(size_t) bytes.
 *
 * Output buffers (caller-allocated):
 *   SVSSearch:      results[k], distances[k].
 *   SVSBatchSearch: results[numQueries * k], distances[numQueries * k],
 *                   numResultsPerQuery[numQueries] (if non-NULL).
 *
 * Error handling - CheckSVSError (defined in svs_wrapper.c):
 *   Unconditionally calls ereport(ERROR) when the SVS error handle indicates
 *   failure. It never returns to the caller on error. The svs_error_free()
 *   calls that follow CheckSVSError in each call site are success-path cleanup
 *   only; they are unreachable on the error path because ereport(ERROR) unwinds
 *   via longjmp.
 */

typedef void *SVSIndexHandle;
typedef void *SVSAlgorithmHandle;
typedef void *SVSStorageHandle;
typedef void *SVSBuilderHandle;

typedef enum
{
	SVS_DISTANCE_L2,
	SVS_DISTANCE_IP,
	SVS_DISTANCE_COSINE
}			SVSDistanceType;

typedef enum
{
	SVS_DTYPE_FLOAT32,
	SVS_DTYPE_FLOAT16,
	SVS_DTYPE_INT8,
	SVS_DTYPE_UINT8,
	SVS_DTYPE_INT4,
	SVS_DTYPE_UINT4
}			SVSDType;

typedef struct SVSBuildConfig
{
	int			graph_degree;
	int			alpha;
	int			search_window_size;
	int			compression_type;		/* 0=none, 1=leanvec, 2=lvq */
	int			compression_primary;	/* Primary quantization type */
	int			compression_secondary;	/* LeanVec secondary / LVQ residual (0 = none) */
	SVSDistanceType distance_type;
	SVSDType	data_type;
	int			dimensions;				/* Vector dimensionality (needed for LeanVec load) */
	int			leanvec_dims;			/* LeanVec reduced dims (-1 = dimensions/2; unused by LVQ) */
	int			build_window_size;		/* Build window size from reloptions (0 = use default) */
	int			search_num_threads;		/* the caller's governed search-thread grant */
	int			numVectors;				/* Vector count on disk (sizes the load-time block) */
}			SVSBuildConfig;

SVSAlgorithmHandle SVSCreateAlgorithm(int graph_degree, int build_window, int search_window, int alpha,
									  bool use_search_history);
void		SVSFreeAlgorithm(SVSAlgorithmHandle algorithm);

SVSStorageHandle SVSCreateSimpleStorage(SVSDType data_type);
SVSStorageHandle SVSCreateLeanVecStorage(int dimensions, int leanvec_dims, int primary_param, int secondary_param);
SVSStorageHandle SVSCreateLVQStorage(int primary_param, int residual_param);

/*
 * Client-visible report for an SVS_ERROR_UNSUPPORTED_HW failure: this build
 * has LVQ/LeanVec compiled in for CPU instructions this machine's processor
 * lacks. Exported (plain strings, no SVS types) so a unit test module can
 * exercise its exact errcode/message/detail/hint shape directly.
 */
void		SVSReportUnsupportedHardware(const char *message, const char *compressionName);

/*
 * Dispatch on compression_type.  Preferred over the three constructors above:
 * build and load must agree on the storage spec, so they should share one
 * decision.  data_type is used only when compression_type selects no
 * compression.
 */
SVSStorageHandle SVSCreateStorageForCompression(int compression_type, SVSDType data_type,
											   int dimensions, int leanvec_dims,
											   int compression_primary, int compression_secondary);
void		SVSFreeStorage(SVSStorageHandle storage);

SVSBuilderHandle SVSCreateBuilder(SVSDistanceType metric, int dimensions, SVSAlgorithmHandle algorithm);
void		SVSFreeBuilder(SVSBuilderHandle builder);
void		SVSBuilderSetStorage(SVSBuilderHandle builder, SVSStorageHandle storage);
void		SVSBuilderSetThreadpool(SVSBuilderHandle builder, int num_threads);
int			SVSDefaultBuildThreads(void);

/*
 * The algorithm/storage/builder handles are always created and freed
 * together: the builder holds a reference to the other two, and every
 * caller wants either all three alive or none of them.  Grouping them
 * as one value gives that lifetime a single owner instead of leaving
 * each caller to free three handles by hand on every exit path.
 */
typedef struct SVSAlgorithmBuilderSpec
{
	int				graph_degree;
	int				build_window_size;	/* 0 = derive from graph_degree */
	int				search_window_size;
	int				alpha;
	bool			use_search_history;
	SVSDistanceType	distance_type;
	SVSDType		data_type;
	int				dimensions;
	int				leanvec_dims;
	int				compression_type;
	int				compression_primary;
	int				compression_secondary;
}			SVSAlgorithmBuilderSpec;

typedef struct SVSAlgorithmBuilderTriple
{
	SVSAlgorithmHandle	algorithm;
	SVSStorageHandle	storage;
	SVSBuilderHandle	builder;
}			SVSAlgorithmBuilderTriple;

SVSAlgorithmBuilderTriple SVSCreateAlgorithmBuilderTriple(const SVSAlgorithmBuilderSpec *spec);
void		SVSFreeAlgorithmBuilderTriple(SVSAlgorithmBuilderTriple *triple);

/*
 * SVSBuildConfig carries the same shape plus fields the triple has no use
 * for (search_num_threads, numVectors) and lacks use_search_history, so
 * callers that already hold a config pass it here instead of restating its
 * fields one by one.
 */
SVSAlgorithmBuilderSpec SVSAlgorithmBuilderSpecFromConfig(const SVSBuildConfig *config,
														   bool use_search_history);

void		SVSSetIndexSearchThreads(SVSIndexHandle index, int num_threads);
void		SVSFreeIndex(SVSIndexHandle index);

int			SVSSearch(Oid indexRelid, SVSIndexHandle index, const float *query, int dimensions, int k, int search_window_size, ItemPointer results, float *distances);

/*
 * Batch search: numQueries row-major query vectors; results/distances are
 * row-major output arrays of numQueries*k entries.
 * numResultsPerQuery (optional): caller-allocated int[numQueries]; filled with
 *   the result count for each query.  Pass NULL if not needed.
 * Returns total results count on success, -1 on error.
 */
int			SVSBatchSearch(Oid indexRelid, SVSIndexHandle index,
						   const float *queryData, int numQueries,
						   int dimensions, int k, int search_window_size,
						   ItemPointer results, float *distances,
						   int *numResultsPerQuery);

typedef struct SVSMemoryBreakdown
{
	uint64		graphBytes;
	uint64		dataBytes;
	uint64		metadataBytes;
}			SVSMemoryBreakdown;

uint64		SVSGetIndexMemoryUsage(SVSIndexHandle index);
void		SVSGetIndexMemoryBreakdown(SVSIndexHandle index, SVSMemoryBreakdown *out);
void		SVSEstimateBuildMemory(SVSBuilderHandle builder, int numVectors, SVSMemoryBreakdown *out,
								   uint64 *blockBytesOut);
uint64		SVSComputeCapacityHeadroomVectors(const SVSBuildConfig *config);
uint64		SVSEstimateSearchMemory(SVSBuilderHandle builder, int searchWindowSize, int numQueries, int numNeighbors,
									int numVectors);

int			SVSSaveIndex(SVSIndexHandle index, const char *path);

SVSIndexHandle SVSBuildDynamicIndex(SVSBuilderHandle builder, const float *data,
									const size_t *ids, int num_vectors, int graph_degree,
									int dimensions, int *error_code);
SVSIndexHandle SVSLoadDynamicIndex(const char *path, const SVSBuildConfig *config);

int			SVSAddPoints(SVSIndexHandle index, const float *points, const size_t *ids, int num_vectors);
int			SVSDeletePoints(SVSIndexHandle index, const size_t *ids, int num_ids);
bool		SVSConsolidate(SVSIndexHandle index);
bool		SVSCompact(SVSIndexHandle index, size_t batchsize);
bool		SVSHasId(SVSIndexHandle index, size_t id);

#endif
