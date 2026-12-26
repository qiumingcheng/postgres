/* Execution-time path choice with actual parameters and visible elements. */
#ifndef GRAPH_PATH_COST_H
#define GRAPH_PATH_COST_H

#include "executor/graph_traverse.h"

typedef enum GgcBatchRoute
{
	GGC_BATCH_FORWARD,
	GGC_BATCH_REVERSE,
	GGC_BATCH_PAIRS
} GgcBatchRoute;

typedef struct GgcBatchCost
{
	double		vertices;
	double		edges;
	double		forward;
	double		backward;
	bool		forward_index;
	bool		backward_index;
} GgcBatchCost;

extern void GgcBatchEstimate(GgcTraverseRequest *r, GgcBatchCost *cost);
extern GgcBatchRoute GgcBatchChoose(const GgcTraverseRequest *r,
									const GgcBatchCost *cost, int starts, int targets,
									bool allow_reverse);

#endif
