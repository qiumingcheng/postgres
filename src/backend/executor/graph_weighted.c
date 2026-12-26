/*-------------------------------------------------------------------------
 * graph_weighted.c
 *
 * Nonnegative shortest paths.  Keep one tentative label per vertex and
 * decrease its key by unlinking and reinserting the same pairing heap node.
 * Only finalized labels become parents, so even a zero-cost cycle cannot
 * give a cyclic witness.  The store validates weights before the search.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <float.h>
#include <math.h>

#include "common/hashfn.h"
#include "executor/graph_traverse_qual.h"
#include "lib/pairingheap.h"
#include "miscadmin.h"
#include "utils/memutils.h"

#include "graph_traverse_memory.inc"

typedef struct WeightedVertex
{
	pairingheap_node pending;
	struct WeightedVertex *next;
	struct WeightedVertex *parent;
	int64		id;
	int64		edge;
	double		distance;
	int			depth;
	bool		settled;
} WeightedVertex;

typedef struct WeightedSearch
{
	Traverse	path;
	pairingheap queue;
	WeightedVertex **buckets;
	WeightedVertex *block;
	int			nslots;
	int			count;
} WeightedSearch;

/* Equal costs need only one witness.  Order tied labels by vertex. */
static int
weighted_compare(const pairingheap_node *a, const pairingheap_node *b, void *arg)
{
	const WeightedVertex *x = pairingheap_const_container(WeightedVertex, pending, a);
	const WeightedVertex *y = pairingheap_const_container(WeightedVertex, pending, b);

	/* A delete-min can merge a very wide set of children. */
	CHECK_FOR_INTERRUPTS();
	if (x->distance != y->distance)
		return x->distance < y->distance ? 1 : -1;
	return (x->id < y->id) - (x->id > y->id);
}

/* Labels have stable addresses for the heap and predecessor links.  Grow
 * only the bucket array, accounting for both arrays while rehashing. */
static void
weighted_resize(WeightedSearch *s)
{
	int			size = s->nslots ? 2 * s->nslots : 64;
	WeightedVertex **buckets;

	buckets = traverse_grow(&s->path, NULL, 0, size, sizeof(*buckets));
	MemSet(buckets, 0, size * sizeof(*buckets));
	for (int i = 0; i < s->nslots; i++)
	{
		WeightedVertex *v = s->buckets[i];

		CHECK_FOR_INTERRUPTS();
		while (v)
		{
			WeightedVertex *next = v->next;
			int			slot = murmurhash64(v->id) & (size - 1);

			CHECK_FOR_INTERRUPTS();
			v->next = buckets[slot];
			buckets[slot] = v;
			v = next;
		}
	}
	if (s->buckets)
	{
		s->path.used -= s->nslots * sizeof(*buckets);
		pfree(s->buckets);
	}
	s->buckets = buckets;
	s->nslots = size;
}

#define WEIGHTED_BLOCK_SIZE 64

static WeightedVertex *
weighted_vertex(WeightedSearch *s, int64 id)
{
	uint64		hash = murmurhash64(id);
	int			slot;
	WeightedVertex *v;

	if (s->nslots)
		for (v = s->buckets[hash & (s->nslots - 1)]; v; v = v->next)
		{
			CHECK_FOR_INTERRUPTS();
			if (v->id == id)
				return v;
		}
	if (s->count == s->nslots)
		weighted_resize(s);
	if (s->count % WEIGHTED_BLOCK_SIZE == 0)
		s->block = traverse_grow(&s->path, NULL, 0, WEIGHTED_BLOCK_SIZE,
								 sizeof(WeightedVertex));
	slot = hash & (s->nslots - 1);
	v = &s->block[s->count++ % WEIGHTED_BLOCK_SIZE];
	*v = (WeightedVertex) {.id = id, .distance = -1, .next = s->buckets[slot]};
	s->buckets[slot] = v;
	return v;
}

static void
weighted_output(Traverse *path, WeightedVertex *v)
{
	GgcTraverseRequest *r = path->req;
	int			depth = v->depth;

	if (depth >= path->capacity)
		traverse_buffers(path, depth);
	r->total_weight = v->distance;
	for (int i = depth; i > 0; i--)
	{
		CHECK_FOR_INTERRUPTS();
		Assert(v->settled && v->depth == i && v->parent);
		path->vertices[i] = v->id;
		path->edges[i - 1] = v->edge;
		v = v->parent;
	}
	Assert(v->id == r->start && !v->parent);
	path->vertices[0] = v->id;
	r->emit(r, depth, path->vertices, path->edges);
}

static void
weighted_expand(WeightedSearch *s, WeightedVertex *from)
{
	GgcTraverseRequest *r = s->path.req;
	GgcNeighbor *items = NULL;
	double	   *weights = NULL;
	int			n;

	n = GgcTraverseWeightedNeighbors(r->store, from->id, r->direction,
									 &items, &weights, -1);
	if (n < 0 || (n && (!items || !weights)))
		elog(ERROR, "incomplete weighted graph expansion");
	if (items)
		traverse_charge(&s->path, GetMemoryChunkSpace(items));
	if (weights)
		traverse_charge(&s->path, GetMemoryChunkSpace(weights));
	for (int i = 0; i < n; i++)
	{
		WeightedVertex *to;
		double		cost = weights[i];
		double		distance;

		CHECK_FOR_INTERRUPTS();
		if (!isfinite(cost) || cost < 0)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("graph edge weight must be finite and nonnegative")));
		to = weighted_vertex(s, items[i].vertex);
		if (to->settled)
			continue;
		/* Subtract the larger term first, so even DBL_MAX plus a small
		 * positive weight is rejected instead of rounding to DBL_MAX. */
		if (Min(from->distance, cost) > DBL_MAX - Max(from->distance, cost))
			ereport(ERROR,
					(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
					 errmsg("graph path weight exceeds the range of double precision")));
		distance = from->distance + cost;
		if (to->distance >= 0)
		{
			if (to->distance <= distance)
				continue;
			pairingheap_remove(&s->queue, &to->pending);
		}
		to->distance = distance;
		to->parent = from;
		to->edge = items[i].edge;
		to->depth = from->depth + 1;
		pairingheap_add(&s->queue, &to->pending);
	}
	if (items)
	{
		s->path.used -= GetMemoryChunkSpace(items);
		pfree(items);
	}
	if (weights)
	{
		s->path.used -= GetMemoryChunkSpace(weights);
		pfree(weights);
	}
}

void
GgcTraverseWeighted(GgcTraverseRequest *r)
{
	WeightedSearch search = {0};
	WeightedVertex *root;

	Assert(CurrentMemoryContext == r->workspace);
	CHECK_FOR_INTERRUPTS();
	search.path.req = r;
	pairingheap_initialize(&search.queue, weighted_compare, NULL);
	root = weighted_vertex(&search, r->start);
	root->distance = 0;
	pairingheap_add(&search.queue, &root->pending);
	while (!pairingheap_is_empty(&search.queue))
	{
		pairingheap_node *node = pairingheap_remove_first(&search.queue);
		WeightedVertex *v = pairingheap_container(WeightedVertex, pending, node);

		CHECK_FOR_INTERRUPTS();
		Assert(!v->settled);
		v->settled = true;
		if (!r->has_target || r->target == v->id)
		{
			weighted_output(&search.path, v);
			if (r->has_target)
				break;
		}
		weighted_expand(&search, v);
	}
}
