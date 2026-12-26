/* Shared, query-local contract for property graph path searches. */
#ifndef GRAPH_TRAVERSE_H
#define GRAPH_TRAVERSE_H

#include "utils/hsearch.h"

typedef enum GgcSearchKind
{
	GGC_SEARCH_PATHS,
	GGC_SEARCH_REACHABLE,
	GGC_SEARCH_SHORTEST,
	GGC_SEARCH_ALL_SHORTEST,
	GGC_SEARCH_SHORTEST_K,
	GGC_SEARCH_SHORTEST_GROUPS
} GgcSearchKind;

typedef enum GgcSearchMode
{
	GGC_MODE_WALK,
	GGC_MODE_TRAIL,
	GGC_MODE_ACYCLIC,
	GGC_MODE_SIMPLE
} GgcSearchMode;

typedef enum GgcSearchDir
{
	GGC_DIR_OUT,
	GGC_DIR_IN,
	GGC_DIR_BOTH
} GgcSearchDir;

/* Parallel edges have separate identities. Each self-loop appears once. */
typedef struct GgcNeighbor
{
	int64		vertex;
	int64		edge;
} GgcNeighbor;

typedef struct GgcTraverseStore GgcTraverseStore;
typedef struct GgcTraverseRequest GgcTraverseRequest;

struct GgcTraverseRequest
{
	GgcTraverseStore *store;
	int64		start;
	bool		has_target;
	int64		target;
	int			min_depth;
	int			max_depth;	/* -1 means unbounded */
	int			k;
	bool		merged;			/* search coalesced compatible prefixes */
	GgcSearchMode mode;
	GgcSearchKind kind;
	GgcSearchDir direction;
	MemoryContext workspace;
	Size		budget;
	/* A zero-length program preserves the ordinary untyped expansion. */
	int			nsteps;
	int		   *steps;
	GgcSearchDir *step_dirs;
	int			ntargets;
	int64	   *targets;
	bool		(*is_target) (GgcTraverseRequest *, int64);
	bool		(*targets_done) (GgcTraverseRequest *);
	double		total_weight;
	void	   *opaque;
	void	   *reverse_map;
	bool		(*feasible) (GgcTraverseRequest *request, int64 vertex, int depth);
	void		(*emit) (GgcTraverseRequest *request, int depth,
						 const int64 *vertices, const int64 *edges);
};

struct ExplainState;
struct FmgrInfo;
extern void GgcExplainGraphPaths(struct FmgrInfo *function, struct ExplainState *es);
extern GgcTraverseStore *GgcTraverseOpen(Oid graph, const char *edge_alias,
									   GgcSearchDir direction, Size budget);
extern GgcTraverseStore *GgcTraverseOpenPattern(Oid graph, const char **edges, int nedges,
											  GgcSearchDir direction, Size budget);
extern int64 GgcTraverseBindVertex(GgcTraverseStore *store, const char *alias, int64 key);
extern int64 GgcTraverseDecode(GgcTraverseStore *store, bool edge, int64 token, const char **alias);
extern void GgcTraverseSetFilters(GgcTraverseStore *store, HTAB *vertices, HTAB *edges);
extern bool GgcTraverseIndexed(GgcTraverseStore *store, GgcSearchDir direction);
extern bool GgcTraverseVertexExists(GgcTraverseStore *store, int64 id);
/* Allocate the array in the caller's CurrentMemoryContext. */
extern int	GgcTraverseNeighbors(GgcTraverseStore *store, int64 id,
								GgcSearchDir direction, GgcNeighbor **result);
extern int	GgcTraverseLimitedNeighbors(GgcTraverseStore *store, int64 id,
										GgcSearchDir direction, GgcNeighbor **result, int limit);
extern bool GgcPrepareDistancePruning(GgcTraverseRequest *request);
extern void GgcTraverseClose(GgcTraverseStore *store);
extern bool GgcTraverseBidirectional(GgcTraverseRequest *request);
extern int	GgcTraverseStepNeighbors(GgcTraverseStore *store, int64 id,
									 GgcSearchDir direction, GgcNeighbor **result,
									 int step, int limit);
extern void GgcTraverseWeighted(GgcTraverseRequest *request);
extern void GgcTraverseRun(GgcTraverseRequest *request);

#endif
