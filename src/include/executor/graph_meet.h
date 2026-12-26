/*-------------------------------------------------------------------------
 * graph_meet.h
 *
 * Join two fixed WALK streams at their common terminal vertex.
 *-------------------------------------------------------------------------
 */
#ifndef GRAPH_MEET_H
#define GRAPH_MEET_H

#include "executor/graph_fixed.h"

typedef struct GgcMeetState GgcMeetState;

/* Packed vertex and edge keys, one hash link and one bucket per row. */
static inline Size
GgcMeetRowBytes(uint32 right_hops)
{
	return (2 * right_hops + 1) * sizeof(int64) + 2 * sizeof(uint32);
}

/*
 * Both streams remain caller-owned. The right stream walks the path in
 * reverse. The caller proves that the common vertex ID is the entire join
 * key, payloads are unused, and rescanning the left stream is safe.
 * Call Begin in the query context. The byte limit covers the right hash
 * records, links and buckets, independently of either child's workspace.
 * Next returns borrowed arrays with the same lifetime as GgcFixedNext.
 */
extern GgcMeetState *GgcMeetBegin(GgcFixedState *left, GgcFixedState *right,
								  uint32 left_hops, uint32 right_hops,
								  Size hash_budget, bool key_only);
extern bool GgcMeetNext(GgcMeetState *state, GgcFixedResult *result);
extern bool GgcMeetKeyOnly(const GgcMeetState *state);
extern bool GgcMeetNextKey(GgcMeetState *state, int64 *key);
extern uint64 GgcMeetVertexChecks(const GgcMeetState *state);

/*
 * Private contract between fixed expansion and the meet executor. A candidate
 * is an edge endpoint, NOT a visible vertex. Only a verified match can escape.
 */
extern void GgcFixedCheckMeetScope(const GgcFixedState *state);
extern bool GgcFixedCanDeferMeet(GgcFixedState *left, GgcFixedState *right);
extern bool GgcFixedNextMeetCandidate(GgcFixedState *state, int64 *key);
extern bool GgcFixedMeetVisible(GgcFixedState *state, int64 key);

extern void GgcMeetRescan(GgcMeetState *state);
extern void GgcMeetEnd(GgcMeetState *state);

/* Nonempty build batches and joined output rows, cumulative across rescans. */
extern uint64 GgcMeetBatches(const GgcMeetState *state);
extern uint64 GgcMeetRows(const GgcMeetState *state);

#endif							/* GRAPH_MEET_H */
