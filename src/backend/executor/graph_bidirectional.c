/*-------------------------------------------------------------------------
 * graph_bidirectional.c
 *    Indexed, single-pair shortest paths, including all ties.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "executor/graph_traverse.h"
#include "miscadmin.h"
#include "utils/memutils.h"

typedef struct SearchVertex SearchVertex;

typedef struct SearchLink
{
	SearchVertex *parent;
	int64		edge;
	struct SearchLink *next;
} SearchLink;

/* Entries in a dynahash table have stable addresses until removal. */
struct SearchVertex
{
	int64		id;
	int			depth;
	SearchLink *links;
	SearchVertex *next;
};

typedef struct SearchSide
{
	HTAB	   *seen;
	SearchVertex *frontier;
	int			size;
	int			depth;
	GgcSearchDir direction;
} SearchSide;

static void
init_side(SearchSide *side, int64 id, GgcSearchDir direction)
{
	HASHCTL		ctl = {0};

	ctl.keysize = sizeof(int64);
	ctl.entrysize = sizeof(SearchVertex);
	ctl.hcxt = CurrentMemoryContext;
	side->seen = hash_create("Graph BFS vertices", 32, &ctl,
							 HASH_CONTEXT | HASH_BLOBS | HASH_ELEM);
	side->frontier = hash_search(side->seen, &id, HASH_ENTER, NULL);
	side->frontier->links = NULL;
	side->frontier->next = NULL;
	side->frontier->depth = 0;
	side->size = 1;
	side->depth = 0;
	side->direction = direction;
}

/*
 * Take the Cartesian product of the predecessor DAGs at one meeting
 * vertex, without materializing either set of paths. The first cut
 * decisions walk back to the source; the rest walk toward the target.
 * Edge IDs keep parallel matches distinct.
 */
static void
join_witnesses(GgcTraverseRequest *r, SearchVertex *left, SearchVertex *right)
{
	int			cut = left->depth;
	int			depth = cut + right->depth;
	int64	   *vertices = palloc_array(int64, depth + 1);
	int64	   *edges = palloc_array(int64, depth);
	SearchLink **choice = palloc_array(SearchLink *, depth);
	int			i = 0;

	Assert(left->id == right->id && depth > 0);
	vertices[cut] = left->id;
	choice[0] = cut ? left->links : right->links;
	while (i >= 0)
	{
		SearchLink *link = choice[i];

		CHECK_FOR_INTERRUPTS();
		if (!link)
		{
			i--;
			continue;
		}
		choice[i] = link->next;
		if (i < cut)
		{
			vertices[cut - 1 - i] = link->parent->id;
			edges[cut - 1 - i] = link->edge;
		}
		else
		{
			vertices[i + 1] = link->parent->id;
			edges[i] = link->edge;
		}
		if (i + 1 == depth)
			r->emit(r, depth, vertices, edges);
		else
		{
			i++;
			choice[i] = i == cut ? right->links : link->parent->links;
		}
	}
	pfree(choice);
	pfree(vertices);
	pfree(edges);
}

/*
 * A shortest path between distinct vertices is vertex-simple. Thus all
 * four path modes agree if there is no lower bound beyond one hop. Do
 * not use this proof for a cycle or a longer minimum distance.
 *
 * Before each expansion the two visited balls are disjoint. Their first
 * intersection is at the newly added layer and the opposite outer layer.
 * For ties, finish the whole layer. Every shortest path crosses this cut
 * at exactly one vertex, even when the two sides grow at different rates.
 */
bool
GgcTraverseBidirectional(GgcTraverseRequest *r)
{
	SearchSide	left;
	SearchSide	right;
	GgcSearchDir reverse;
	bool		ties = r->kind == GGC_SEARCH_ALL_SHORTEST ||
		(r->kind == GGC_SEARCH_SHORTEST_GROUPS && r->k == 1);
	Size		used = 0;

	if (!r->has_target || r->start == r->target || r->min_depth > 1 ||
		(!ties && r->kind != GGC_SEARCH_SHORTEST && r->kind != GGC_SEARCH_REACHABLE &&
		 !(r->kind == GGC_SEARCH_SHORTEST_K && r->k == 1)) ||
		!GgcTraverseIndexed(r->store, GGC_DIR_BOTH))
		return false;
	reverse = r->direction == GGC_DIR_OUT ? GGC_DIR_IN :
		r->direction == GGC_DIR_IN ? GGC_DIR_OUT : GGC_DIR_BOTH;
	init_side(&left, r->start, r->direction);
	init_side(&right, r->target, reverse);

	while (left.frontier && right.frontier &&
		   (r->max_depth < 0 || left.depth + right.depth < r->max_depth))
	{
		bool		forward = left.size < right.size ||
			(left.size == right.size && left.depth <= right.depth);
		SearchSide *side = forward ? &left : &right;
		SearchSide *other = forward ? &right : &left;
		SearchVertex *pending = side->frontier;
		bool		met = false;

		side->frontier = NULL;
		side->size = 0;
		side->depth++;
		for (; pending; pending = pending->next)
		{
			GgcNeighbor *items;
			int			n;

			CHECK_FOR_INTERRUPTS();
			n = GgcTraverseNeighbors(r->store, pending->id, side->direction, &items);
			for (int i = 0; i < n; i++)
			{
				SearchVertex *node;
				SearchVertex *match;
				SearchLink *link;
				bool		found;

				CHECK_FOR_INTERRUPTS();
				match = hash_search(other->seen, &items[i].vertex, HASH_FIND, NULL);
				if (met && !match)
					continue;
				node = hash_search(side->seen, &items[i].vertex, HASH_ENTER, &found);
				if (found && (!ties || node->depth != side->depth))
					continue;
				if (!found)
				{
					node->depth = side->depth;
					node->links = NULL;
					node->next = side->frontier;
					side->frontier = node;
					side->size++;
					/* Include a share of the path reconstruction buffers. */
					used += sizeof(SearchVertex) + 64;
				}
				used += sizeof(SearchLink) + 16;
				if (used > r->budget)
					ereport(ERROR,
							(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
							 errmsg("bidirectional graph search exceeds the memory budget")));
				link = palloc_object(SearchLink);
				link->parent = pending;
				link->edge = items[i].edge;
				link->next = node->links;
				node->links = link;
				if (!match)
					continue;
				Assert(match->depth == other->depth);
				met = true;
				if (!ties)
				{
					join_witnesses(r, forward ? node : match, forward ? match : node);
					return true;
				}
			}
			if (items)
				pfree(items);
		}
		if (met)
		{
			for (SearchVertex *v = side->frontier; v; v = v->next)
			{
				SearchVertex *match = hash_search(other->seen, &v->id, HASH_FIND, NULL);

				CHECK_FOR_INTERRUPTS();
				if (match)
					join_witnesses(r, forward ? v : match, forward ? match : v);
			}
			return true;
		}
	}
	return true;
}

/*
 * A short reverse search also helps selectors for which merely finding
 * the first meeting vertex would be incorrect. A WALK distance is a
 * lower bound even if the forward search forbids repeated edges/vertices.
 * This is only a rejection test. Never discard a valid prefix on the
 * basis of an incomplete reverse layer.
 */
typedef struct ReverseDistance
{
	HTAB	   *seen;
	int			complete;
} ReverseDistance;

static bool
can_finish(GgcTraverseRequest *r, int64 vertex, int depth)
{
	ReverseDistance *map = r->reverse_map;
	int			remaining = r->max_depth - depth;
	SearchVertex *v;

	if (remaining > map->complete)
		return true;
	v = hash_search(map->seen, &vertex, HASH_FIND, NULL);
	return v && v->depth <= remaining;
}

bool
GgcPrepareDistancePruning(GgcTraverseRequest *r)
{
	SearchSide	side;
	GgcSearchDir reverse;
	ReverseDistance *map;
	int			limit;

	if (!r->has_target || r->max_depth < 3)
		return false;
	reverse = r->direction == GGC_DIR_OUT ? GGC_DIR_IN :
		r->direction == GGC_DIR_IN ? GGC_DIR_OUT : GGC_DIR_BOTH;
	if (!GgcTraverseIndexed(r->store, reverse))
		return false;
	/* Never spend more than a fraction of the search budget on the
	 * optional map. Count probes as well as keys to bound parallel edges. */
	limit = r->budget / 8 / (sizeof(SearchVertex) + 64);
	map = palloc0_object(ReverseDistance);
	init_side(&side, r->target, reverse);
	map->seen = side.seen;
	while (side.frontier && map->complete < r->max_depth / 2 && limit > 0)
	{
		SearchVertex *pending = side.frontier;

		side.frontier = NULL;
		for (; pending; pending = pending->next)
		{
			GgcNeighbor *items;
			int			n;

			CHECK_FOR_INTERRUPTS();
			n = GgcTraverseLimitedNeighbors(r->store, pending->id, reverse, &items, limit);
			if (n < 0)
				goto finish;
			limit -= n;
			for (int i = 0; i < n; i++)
			{
				SearchVertex *v;
				bool		found;

				CHECK_FOR_INTERRUPTS();
				v = hash_search(side.seen, &items[i].vertex, HASH_ENTER, &found);
				if (!found)
				{
					v->depth = map->complete + 1;
					v->next = side.frontier;
					side.frontier = v;
				}
			}
			if (items)
				pfree(items);
		}
		map->complete++;
	}
finish:
	if (!map->complete)
	{
		hash_destroy(side.seen);
		pfree(map);
		return false;
	}
	r->reverse_map = map;
	r->feasible = can_finish;
	return true;
}
