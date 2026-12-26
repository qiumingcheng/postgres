/* Query-local property predicates and ordered graph expansion. */
#ifndef GRAPH_TRAVERSE_QUAL_H
#define GRAPH_TRAVERSE_QUAL_H

#include "executor/graph_traverse.h"
#include "utils/jsonb.h"

extern void GgcTraverseSetQuals(GgcTraverseStore *store, Jsonb *filters,
								Size budget);
/* Bind after installing predicates. Validate all usable edges before search. */
extern void GgcTraverseSetWeight(GgcTraverseStore *store, const char *property);
/* Both arrays are allocated in the caller's context and have equal length. */
extern int	GgcTraverseWeightedNeighbors(GgcTraverseStore *store, int64 id,
										 GgcSearchDir direction, GgcNeighbor **result,
										 double **weights, int limit);
extern double GgcTraverseSampleFanout(GgcTraverseStore *store, int64 id,
									  GgcSearchDir direction, double estimate);
extern void GgcTraverseEstimate(GgcTraverseStore *store, GgcSearchDir direction,
								double *vertices, double *edges,
								double *fanout, double *reverse_fanout);

#endif
