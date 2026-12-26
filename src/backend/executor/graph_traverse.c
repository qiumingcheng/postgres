/*-------------------------------------------------------------------------
 * graph_traverse.c
 *
 * Single-source path searches over a graph neighbor iterator.  Edge IDs,
 * including those of parallel edges, are part of the path identity.
 *
 * PATHS streams a depth-first enumeration.  The other selectors visit
 * complete distance layers.  When continuations are independent of the
 * prefix, same-layer prefixes share a predecessor DAG.  Otherwise a queue
 * entry represents a single history and endpoint quotas only affect output.
 * No search or witness reconstruction recurses on the backend stack.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "common/hashfn.h"
#include "executor/graph_traverse.h"
#include "miscadmin.h"
#include "utils/memutils.h"

#include "graph_traverse_memory.inc"

/* The phase at a vertex selects its next edge.  Only phase zero can
 * terminate a path.  The non-pattern case has a single implicit phase. */
static inline int
traverse_phase(GgcTraverseRequest *r, int depth)
{
	return r->nsteps > 1 ? depth % r->nsteps : 0;
}

static inline bool
traverse_target(GgcTraverseRequest *r, int64 id)
{
	if (r->has_target)
		return id == r->target;
	return !r->is_target || r->is_target(r, id);
}

static int
traverse_neighbors(Traverse *t, int64 id, int phase, GgcNeighbor **items)
{
	GgcTraverseRequest *r = t->req;
	int			n;

	*items = NULL;
	if (r->nsteps)
		n = GgcTraverseStepNeighbors(r->store, id, r->step_dirs[phase],
									 items, r->steps[phase], -1);
	else
		n = GgcTraverseNeighbors(r->store, id, r->direction, items);
	if (*items)
		traverse_charge(t, GetMemoryChunkSpace(*items));
	return n;
}

static void
traverse_release(Traverse *t, GgcNeighbor *items)
{
	if (items)
	{
		t->used -= GetMemoryChunkSpace(items);
		pfree(items);
	}
}

/* Frames double as the collision chains for the active path's edge
 * (TRAIL) or vertex (ACYCLIC/SIMPLE) membership set.  Popping always
 * removes a bucket head.  Paths never compete for a global visited bit. */
typedef struct PathFrame
{
	GgcNeighbor *items;
	int			count;
	int			next;
	int			link;
} PathFrame;

static int64
path_key(Traverse *t, int depth)
{
	return t->req->mode == GGC_MODE_TRAIL ?
		t->edges[depth - 1] : t->vertices[depth];
}

static void
path_insert(Traverse *t, PathFrame *stack, int *heads, int depth)
{
	int			slot = murmurhash64(path_key(t, depth)) & (t->capacity - 1);

	stack[depth].link = heads[slot];
	heads[slot] = depth + 1;
}

static void
traverse_paths(Traverse *t)
{
	GgcTraverseRequest *r = t->req;
	PathFrame  *stack = NULL;
	int		   *heads = NULL;
	int			depth = 0;
	int			first = r->mode == GGC_MODE_TRAIL ? 1 : 0;
	int64		incoming = r->start;
	bool		enter = true;

	for (;;)
	{
		PathFrame  *frame;
		int64		v;
		bool		keyed = r->mode != GGC_MODE_WALK && depth >= first;

		CHECK_FOR_INTERRUPTS();
		if (depth == t->capacity)
		{
			int			old = t->capacity;

			traverse_buffers(t, depth);
			stack = traverse_grow(t, stack, old, t->capacity, sizeof(PathFrame));
			if (r->mode != GGC_MODE_WALK)
			{
				heads = traverse_grow(t, heads, old, t->capacity, sizeof(int));
				MemSet(heads, 0, t->capacity * sizeof(int));
				for (int i = first; i < depth; i++)
				{
					CHECK_FOR_INTERRUPTS();
					path_insert(t, stack, heads, i);
				}
			}
		}
		if (enter)
			t->vertices[depth] = incoming;
		frame = &stack[depth];
		v = t->vertices[depth];
		if (enter)
		{
			int			phase = traverse_phase(r, depth);
			bool		at_target = r->has_target && v == r->target;
			bool		closed = r->mode == GGC_MODE_SIMPLE && depth && v == r->start;

			if (!phase && depth >= r->min_depth && traverse_target(r, v))
				r->emit(r, depth, t->vertices, t->edges);
			*frame = (PathFrame) {0};
			if (keyed)
				path_insert(t, stack, heads, depth);
			if (depth != r->max_depth && !closed &&
				!(at_target && (r->mode == GGC_MODE_ACYCLIC ||
								(r->mode == GGC_MODE_SIMPLE && depth))))
				frame->count = traverse_neighbors(t, v, phase, &frame->items);
			enter = false;
		}
		if (frame->next == frame->count)
		{
			traverse_release(t, frame->items);
			if (keyed)
				heads[murmurhash64(path_key(t, depth)) & (t->capacity - 1)] = frame->link;
			if (!depth)
				return;
			depth--;
		}
		else
		{
			GgcNeighbor next = frame->items[frame->next++];

			/* Long chains need only the active path, not a neighbor
			 * allocation at every level. */
			if (frame->next == frame->count)
			{
				traverse_release(t, frame->items);
				frame->items = NULL;
			}
			if (r->feasible && !r->feasible(r, next.vertex, depth + 1))
				continue;
			if (heads && !(r->mode == GGC_MODE_SIMPLE && next.vertex == r->start))
			{
				int64		key = r->mode == GGC_MODE_TRAIL ? next.edge : next.vertex;
				int			pos = heads[murmurhash64(key) & (t->capacity - 1)];

				while (pos && path_key(t, pos - 1) != key)
				{
					CHECK_FOR_INTERRUPTS();
					pos = stack[pos - 1].link;
				}
				if (pos)
					continue;
			}
			t->edges[depth++] = next.edge;
			incoming = next.vertex;
			enter = true;
		}
	}
}

/* A vertex can appear at multiple depths before the lower bound, and
 * at multiple eligible depths for k selectors.  Only the latest layer
 * needs an index; earlier layers remain addressable by predecessor ID. */
typedef struct Visit
{
	int64		id;
	int			node;			/* one-based, zero marks an empty hash slot */
	int			depth;			/* last depth admitted to the quota */
	int			taken;			/* qualifying paths or groups, capped at k */
	int			phase;			/* next step in a repeated WALK pattern */
} Visit;

typedef struct FrontierNode
{
	int64		id;
	int			first;			/* first predecessor, -1 at root */
	int			paths;			/* saturated count for individual path selectors */
	bool		output;
} FrontierNode;

typedef struct Predecessor
{
	int64		edge;
	int			parent;
	int			next;
} Predecessor;

typedef struct LayerSearch
{
	Traverse   *t;
	Visit	   *visits;
	int			slots;
	int			occupied;
	FrontierNode *nodes;
	int			nnodes;
	int			nodecap;
	Predecessor *preds;
	int			npreds;
	int			predcap;
	int		   *cursor;
	bool		merge;
	bool		groups;
	int			limit;
} LayerSearch;

static Visit *
visit_slot(Visit *table, int slots, int64 id, int phase)
{
	uint64		key = (uint64) id ^ ((uint64) phase << 32);
	int			slot = murmurhash64(key) & (slots - 1);

	while (table[slot].node &&
		   (table[slot].id != id || table[slot].phase != phase))
	{
		CHECK_FOR_INTERRUPTS();
		slot = (slot + 1) & (slots - 1);
	}
	return table + slot;
}

static Visit *
visit_get(LayerSearch *s, int64 id, int phase)
{
	Visit	   *v;

	if (!s->slots || s->occupied >= s->slots * 3 / 4)
	{
		int			size = s->slots ? s->slots * 2 : 32;
		Visit	   *table = traverse_grow(s->t, NULL, 0, size, sizeof(Visit));

		MemSet(table, 0, size * sizeof(Visit));
		for (int i = 0; i < s->slots; i++)
		{
			CHECK_FOR_INTERRUPTS();
			if (s->visits[i].node)
				*visit_slot(table, size, s->visits[i].id,
							s->visits[i].phase) = s->visits[i];
		}
		if (s->visits)
		{
			s->t->used -= s->slots * sizeof(Visit);
			pfree(s->visits);
		}
		s->slots = size;
		s->visits = table;
	}
	v = visit_slot(s->visits, s->slots, id, phase);
	if (!v->node)
	{
		v->id = id;
		v->phase = phase;
		v->depth = -1;
		s->occupied++;
	}
	return v;
}

static int
layer_node(LayerSearch *s, int64 id, bool output)
{
	int			index = s->nnodes++;

	if (index == s->nodecap)
	{
		int			size = index ? index * 2 : 32;

		s->nodes = traverse_grow(s->t, s->nodes, index, size, sizeof(FrontierNode));
		s->nodecap = size;
	}
	s->nodes[index] = (FrontierNode) {id, -1, 0, output};
	return index;
}

static void
layer_link(LayerSearch *s, int index, int parent, int64 edge, int paths)
{
	FrontierNode *node = &s->nodes[index];

	if (s->npreds == s->predcap)
	{
		int			size = s->npreds ? s->npreds * 2 : 32;

		s->preds = traverse_grow(s->t, s->preds, s->npreds, size, sizeof(Predecessor));
		s->predcap = size;
	}
	s->preds[s->npreds] = (Predecessor) {edge, parent, node->first};
	node->first = s->npreds++;
	node->paths += paths;
}

/* Iterate the product of predecessor choices from the endpoint back to
 * depth zero.  No multiplication of potentially exponential counts. */
static void
layer_output(LayerSearch *s, int index, int depth)
{
	Traverse   *t = s->t;
	int			pos = depth;
	int			left = s->nodes[index].paths;

	if (depth >= t->capacity)
	{
		int			old = t->capacity;

		traverse_buffers(t, depth);
		s->cursor = traverse_grow(t, s->cursor, old, t->capacity, sizeof(int));
	}
	t->vertices[pos] = s->nodes[index].id;
	s->cursor[pos] = s->nodes[index].first;
	while (pos <= depth)
	{
		CHECK_FOR_INTERRUPTS();
		if (pos == 0)
		{
			t->req->emit(t->req, depth, t->vertices, t->edges);
			if (!s->groups && --left == 0)
				break;
			pos++;
		}
		else if (s->cursor[pos] < 0)
			pos++;
		else
		{
			Predecessor *p = &s->preds[s->cursor[pos]];

			s->cursor[pos--] = p->next;
			t->edges[pos] = p->edge;
			t->vertices[pos] = s->nodes[p->parent].id;
			s->cursor[pos] = s->nodes[p->parent].first;
		}
	}
}

/* WALK can always replace an eligible prefix with a shorter eligible
 * prefix ending at the same vertex.  For a lower bound above zero, no
 * such replacement is allowed across distinct pre-bound layers.
 *
 * Without a positive length requirement, shortest walks are acyclic.
 * With a lower bound of one, a shortest return to the source may close
 * a simple cycle.  Traversing an undirected edge twice is a legal SIMPLE
 * return but not a TRAIL, so keep histories for that case. */
static bool
layer_can_merge(GgcTraverseRequest *r, int limit)
{
	if (r->mode == GGC_MODE_WALK)
		return true;
	/* A shortest path in the product graph can revisit a physical
	 * vertex or edge at a different phase.  Check the entire history. */
	if (r->nsteps > 1 || limit > 1 || r->min_depth > 1)
		return false;
	return !(r->min_depth == 1 && r->mode == GGC_MODE_TRAIL &&
			 (r->nsteps ? r->step_dirs[0] : r->direction) == GGC_DIR_BOTH &&
			 (!r->has_target || r->target == r->start));
}

/* Only needed for a previously encountered neighbor: a repeated edge
 * also implies a repeated vertex.  Each history has just one parent. */
static bool
layer_legal(LayerSearch *s, int parent, GgcNeighbor next)
{
	GgcTraverseRequest *r = s->t->req;

	Assert(!s->merge && r->mode != GGC_MODE_WALK);
	if (r->mode == GGC_MODE_SIMPLE && next.vertex == r->start)
		return true;
	for (;;)
	{
		int			link = s->nodes[parent].first;

		CHECK_FOR_INTERRUPTS();
		if (r->mode != GGC_MODE_TRAIL && s->nodes[parent].id == next.vertex)
			return false;
		if (link < 0)
			return true;
		if (r->mode == GGC_MODE_TRAIL && s->preds[link].edge == next.edge)
			return false;
		parent = s->preds[link].parent;
	}
}

/* Add one physical edge.  Return true only after the target has acquired
 * its final path or final group.  A group must still finish this layer. */
static bool
layer_step(LayerSearch *s, int parent, GgcNeighbor next, int depth, int phase)
{
	GgcTraverseRequest *r = s->t->req;
	bool		target = !phase && r->has_target && next.vertex == r->target;
	bool		eligible = depth >= r->min_depth && (!phase || s->merge);
	Visit	   *v;
	bool		same;
	bool		admit;
	int			index;
	int			paths = 0;

	if (next.vertex == r->start &&
		(r->mode == GGC_MODE_ACYCLIC ||
		 (s->merge && r->mode != GGC_MODE_WALK && r->has_target && !target)))
		return false;
	/* At or above the lower bound every retained WALK prefix at the
	 * same (vertex, phase) can take the same suffix.  Its quota bounds
	 * expansion even for non-target vertices and intermediate phases.
	 * Before the bound only equal-length prefixes are interchangeable.
	 *
	 * Without merging, the visited test must see physical identities
	 * across ALL phases, and only complete groups consume a quota. */
	v = visit_get(s, next.vertex, s->merge ? phase : 0);
	if (!s->merge && v->node && !layer_legal(s, parent, next))
		return false;

	same = v->depth == depth;
	admit = !eligible || v->taken < s->limit || (s->groups && same);
	if (s->merge && !admit)
		return false;
	if (s->merge && same)
		index = v->node - 1;
	else
	{
		index = layer_node(s, next.vertex, !phase && eligible && admit &&
						   traverse_target(r, next.vertex));
		v->node = index + 1;
	}
	if (admit)
	{
		if (s->groups)
		{
			if (eligible && !same)
				v->taken++;
		}
		else
		{
			int			room = s->limit - (eligible ? v->taken : s->nodes[index].paths);

			if (room == 0)
				return false;
			paths = Min(room, s->nodes[parent].paths);
			if (eligible)
				v->taken += paths;
		}
		v->depth = depth;
	}
	/* Even an over-quota history can be the only legal way to reach a
	 * different endpoint.  Retain it as a single prefix in that case. */
	if (!s->merge && !s->groups)
		paths = 1;
	layer_link(s, index, parent, next.edge, paths);
	return target && eligible && v->taken == s->limit;
}

static void
traverse_layers(Traverse *t)
{
	GgcTraverseRequest *r = t->req;
	LayerSearch search = {.t = t};
	LayerSearch *s = &search;
	Visit	   *root;
	int			begin = 0;
	int			phase = 0;
	bool		done = false;

	s->groups = r->kind == GGC_SEARCH_ALL_SHORTEST ||
		r->kind == GGC_SEARCH_SHORTEST_GROUPS;
	s->limit = r->kind == GGC_SEARCH_SHORTEST_K ||
		r->kind == GGC_SEARCH_SHORTEST_GROUPS ? r->k : 1;
	s->merge = layer_can_merge(r, s->limit);
	r->merged = s->merge;
	root = visit_get(s, r->start, 0);
	root->node = layer_node(s, r->start, false) + 1;
	root->depth = 0;
	s->nodes[0].paths = 1;
	if (r->min_depth == 0)
	{
		root->taken = 1;
		if (traverse_target(r, r->start))
			layer_output(s, 0, 0);
		if (r->targets_done && r->targets_done(r))
			return;
		if (r->has_target && r->target == r->start &&
			(s->limit == 1 || r->mode == GGC_MODE_ACYCLIC))
			return;
	}
	for (int depth = 1; begin < s->nnodes &&
		 (r->max_depth < 0 || depth <= r->max_depth); depth++)
	{
		int			end = s->nnodes;
		int			next_phase = traverse_phase(r, depth);
		bool		target_first = !next_phase && r->has_target && depth >= r->min_depth;
		int			passes = target_first && depth != r->max_depth ? 2 : 1;

		for (int i = begin; i < end; i++)
		{
			int64		v = s->nodes[i].id;
			GgcNeighbor *items;
			int			n;

			CHECK_FOR_INTERRUPTS();
			if (i && ((r->mode == GGC_MODE_SIMPLE && v == r->start) ||
					  (r->has_target && v == r->target &&
					   (r->mode == GGC_MODE_ACYCLIC || r->mode == GGC_MODE_SIMPLE))))
				continue;
			n = traverse_neighbors(t, v, phase, &items);
			/* Inspect target edges before queuing other prefixes. Once a
			 * final group is found only its remaining ties can matter. */
			for (int pass = 0; pass < passes; pass++)
			{
				for (int j = 0; j < n; j++)
				{
					CHECK_FOR_INTERRUPTS();
					if (target_first && (items[j].vertex == r->target) != (pass == 0))
						continue;
					if (r->feasible && !r->feasible(r, items[j].vertex, depth))
						continue;
					if (layer_step(s, i, items[j], depth, next_phase))
					{
						done = true;
						if (!s->groups)
							break;
					}
				}
				if (done)
					break;
			}
			traverse_release(t, items);
			if (done && !s->groups)
				break;
		}
		for (int i = end; i < s->nnodes; i++)
		{
			CHECK_FOR_INTERRUPTS();
			if (s->nodes[i].output)
				layer_output(s, i, depth);
		}
		/* Only a fully emitted boundary layer contains all tied paths
		 * to every requested endpoint, including the final k-th group. */
		if (done || (r->targets_done && !next_phase &&
					 depth >= r->min_depth && r->targets_done(r)))
			break;
		phase = next_phase;
		begin = end;
	}
}

void
GgcTraverseRun(GgcTraverseRequest *request)
{
	Traverse	state = {.req = request};

	Assert(CurrentMemoryContext == request->workspace);
	Assert(request->min_depth >= 0 && request->max_depth >= -1);
	Assert(!request->nsteps || (request->steps && request->step_dirs));
	CHECK_FOR_INTERRUPTS();
	/* With no upper bound, WALK enumeration may never end. For ranked
	 * selectors a vertex admits at most k qualifying distances (or paths)
	 * after the finite lower bound, even on a cycle. */
	if (request->mode == GGC_MODE_WALK && request->max_depth < 0 &&
		request->kind == GGC_SEARCH_PATHS)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("this graph walk requires an upper bound")));
	if (request->has_target && request->target == request->start &&
		request->min_depth > 0 && request->mode == GGC_MODE_ACYCLIC)
		return;
	if (request->kind == GGC_SEARCH_PATHS)
		traverse_paths(&state);
	else
		traverse_layers(&state);
}
