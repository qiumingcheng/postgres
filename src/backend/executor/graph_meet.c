/*-------------------------------------------------------------------------
 * graph_meet.c
 *
 * Bounded hash join of two fixed graph expansions. Each right binding
 * belongs to exactly one batch. Probe every batch with the full left bag.
 * Neither a repeated key nor identical path contents suppress a match.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "common/hashfn.h"
#include "executor/graph_meet.h"
#include "miscadmin.h"
#include "utils/memutils.h"

struct GgcMeetState
{
	MemoryContext context;
	GgcFixedState *left;
	GgcFixedState *right;
	uint32		left_hops;
	uint32		right_hops;

	/* One packed allocation. Chain positions are one-based, zero is NIL. */
	int64	   *records;
	uint32	   *links;
	uint32	   *buckets;
	uint32		stride;			/* int64s per record, including the key */
	uint32		capacity;
	uint32		allocated;
	uint32		count;
	uint32		match;			/* next chain position for current left row */
	bool		left_seen;
	bool		right_done;
	bool		finished;

	int64	   *vertices;
	int64	   *edges;
	GgcFixedResult output;
	uint64		batches;
	uint64		rows;
};

GgcMeetState *
GgcMeetBegin(GgcFixedState *left, GgcFixedState *right,
			 uint32 left_hops, uint32 right_hops, Size hash_budget)
{
	MemoryContext context;
	GgcMeetState *state;
	uint32		hops;
	bool	   *nulls;

	if (!left || !right || left == right || !left_hops || !right_hops ||
		left_hops > PG_INT16_MAX || right_hops > PG_INT16_MAX)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invalid graph meet inputs")));

	context = AllocSetContextCreate(CurrentMemoryContext,
									"fixed graph meet", ALLOCSET_SMALL_SIZES);
	state = MemoryContextAllocZero(context, sizeof(*state));
	state->context = context;
	state->left = left;
	state->right = right;
	state->left_hops = left_hops;
	state->right_hops = right_hops;
	state->stride = 2 * right_hops + 1;
	state->capacity = Min(hash_budget, MaxAllocSize) / GgcMeetRowBytes(state->right_hops);
	if (state->capacity == 0)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("graph meet hash budget cannot hold one binding")));

	hops = left_hops + right_hops;
	state->vertices = MemoryContextAlloc(context, (hops + 1) * sizeof(int64));
	state->edges = MemoryContextAlloc(context, hops * sizeof(int64));
	state->output.hop_count = hops;
	state->output.vertices = state->vertices;
	state->output.edges = state->edges;
	state->output.payloads = MemoryContextAllocZero(context, hops * sizeof(Datum));
	nulls = MemoryContextAlloc(context, hops * sizeof(bool));
	memset(nulls, true, hops * sizeof(bool));
	state->output.payload_nulls = nulls;
	return state;
}

/* Copy the borrowed right path in output order, starting at the meet key. */
static bool
meet_build(GgcMeetState *state)
{
	uint32		r = state->right_hops;
	uint32		n = 0;

	while (!state->right_done && n < state->capacity)
	{
		GgcFixedResult row;
		int64	   *record;

		CHECK_FOR_INTERRUPTS();
		if (!GgcFixedNext(state->right, &row))
		{
			state->right_done = true;
			break;
		}
		if (row.hop_count != r)
			elog(ERROR, "unexpected right graph meet path length");

		/* Grow only for actual bindings. The old links are already dead. */
		if (n == state->allocated)
		{
			Size		bytes;

			state->allocated = Min(state->capacity, n ? 2 * n : 16);
			bytes = state->allocated * GgcMeetRowBytes(state->right_hops);
			if (state->records)
				state->records = repalloc(state->records, bytes);
			else
				state->records = MemoryContextAlloc(state->context, bytes);
		}
		record = state->records + n * state->stride;
		record[0] = row.vertices[r];
		for (uint32 i = 0; i < r; i++)
		{
			record[1 + i] = row.vertices[r - 1 - i];
			record[1 + r + i] = row.edges[r - 1 - i];
		}
		n++;
	}
	if (!n)
		return false;

	/* Reverse insertion preserves the right stream order within a chain. */
	state->count = n;
	state->links = (uint32 *) (state->records + n * state->stride);
	state->buckets = state->links + n;
	MemSet(state->buckets, 0, n * sizeof(uint32));
	for (uint32 i = n; i > 0; i--)
	{
		int64		key = state->records[(i - 1) * state->stride];
		uint32		bucket = murmurhash64((uint64) key) % n;

		CHECK_FOR_INTERRUPTS();
		state->links[i - 1] = state->buckets[bucket];
		state->buckets[bucket] = i;
	}

	/* Delay the rewind until a further nonempty batch actually exists. */
	if (state->left_seen)
		GgcFixedRescan(state->left);
	state->left_seen = false;
	state->batches++;
	return true;
}

bool
GgcMeetNext(GgcMeetState *state, GgcFixedResult *result)
{
	uint32		l = state->left_hops;
	uint32		r = state->right_hops;

	while (!state->finished)
	{
		GgcFixedResult left;

		CHECK_FOR_INTERRUPTS();
		if (state->match)
		{
			uint32		index = state->match - 1;
			int64	   *record = state->records + index * state->stride;

			state->match = state->links[index];
			if (record[0] != state->vertices[l])
				continue;

			/* The left prefix already contains the shared vertex. */
			memcpy(state->vertices + l + 1, record + 1, r * sizeof(int64));
			memcpy(state->edges + l, record + 1 + r, r * sizeof(int64));
			/* Different right paths can change all but the left prefix. */
			state->output.binding_ordinal = ++state->rows;
			state->output.prefix_ordinal = state->rows;
			*result = state->output;
			return true;
		}

		if (!state->count && !meet_build(state))
			break;
		if (!GgcFixedNext(state->left, &left))
		{
			if (!state->left_seen || state->right_done)
				break;
			state->count = 0;
			continue;
		}
		state->left_seen = true;
		if (left.hop_count != l)
			elog(ERROR, "unexpected left graph meet path length");
		state->match = state->buckets[murmurhash64((uint64) left.vertices[l]) %
									 state->count];
		if (state->match)
		{
			memcpy(state->vertices, left.vertices, (l + 1) * sizeof(int64));
			memcpy(state->edges, left.edges, l * sizeof(int64));
		}
	}
	state->finished = true;
	return false;
}

void
GgcMeetRescan(GgcMeetState *state)
{
	state->count = state->match = 0;
	state->left_seen = state->right_done = state->finished = false;
	GgcFixedRescan(state->left);
	GgcFixedRescan(state->right);
}

void
GgcMeetEnd(GgcMeetState *state)
{
	if (state)
		MemoryContextDelete(state->context);
}

uint64
GgcMeetBatches(const GgcMeetState *state)
{
	return state ? state->batches : 0;
}

uint64
GgcMeetRows(const GgcMeetState *state)
{
	return state ? state->rows : 0;
}
