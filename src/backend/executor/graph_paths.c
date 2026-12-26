/*-------------------------------------------------------------------------
 * graph_paths.c
 *    SQL interface to query-local property graph searches. Keep path
 *    filtering and path selection inside the same snapshot and invocation.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "catalog/pg_type_d.h"
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#include "executor/graph_path_cost.h"
#include "executor/graph_traverse_qual.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

typedef enum PathForm
{
	PATH_SINGLE,
	PATH_MIXED,
	PATH_SEQUENCE,
	PATH_BATCH,
	PATH_WEIGHTED
} PathForm;

typedef struct GraphTarget
{
	int64		id;
	int			last_depth;
	int			taken;
	int			source;
} GraphTarget;

typedef struct PathOutput
{
	ReturnSetInfo *rsinfo;
	MemoryContext scratch;
	bool		mixed;
	bool		weighted;
	bool		reverse;
	HTAB	   *wanted;
	int			source;
	int			remaining;
} PathOutput;

static int
path_option(const char *value, const char *const *options, int n, const char *name)
{
	for (int i = 0; i < n; i++)
		if (pg_strcasecmp(value, options[i]) == 0)
			return i;
	ereport(ERROR,
			(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
			 errmsg("invalid graph %s: \"%s\"", name, value)));
	pg_unreachable();
}

static void
read_path_request(FunctionCallInfo fcinfo, GgcTraverseRequest *r, PathForm form)
{
	static const char *const kinds[] = {
		"paths", "reachable", "shortest", "all_shortest", "shortest_k", "shortest_groups"
	};
	static const char *const modes[] = {"walk", "trail", "acyclic", "simple"};
	static const char *const dirs[] = {"out", "in", "both"};

	bool		sequence = form == PATH_SEQUENCE;
	bool		mixed = sequence || form == PATH_MIXED;
	bool		batch = form == PATH_BATCH;
	int			base = sequence ? 7 : mixed ? 6 : 4;
	int			required = form == PATH_WEIGHTED ? 6 : base + (sequence ? 5 : 6);

	for (int i = 0; i < required; i++)
		if (i != base - 1 && (form == PATH_WEIGHTED || i != base + 1) &&
			!(mixed && i == base - 2) && PG_ARGISNULL(i))
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("graph search argument %d must not be null", i + 1)));
	r->has_target = !batch && !PG_ARGISNULL(base - 1);
	if (mixed && PG_ARGISNULL(base - 2) != PG_ARGISNULL(base - 1))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("graph target element and key must be specified together")));
	if (!batch)
		r->start = PG_GETARG_INT64(base - (mixed ? 3 : 2));
	if (r->has_target)
		r->target = PG_GETARG_INT64(base - 1);
	if (form == PATH_WEIGHTED)
	{
		r->direction = path_option(text_to_cstring(PG_GETARG_TEXT_PP(5)),
								   dirs, lengthof(dirs), "direction");
		r->max_depth = -1;
		r->kind = GGC_SEARCH_SHORTEST;
		r->k = 1;
		return;
	}
	r->min_depth = PG_GETARG_INT32(base);
	r->max_depth = PG_ARGISNULL(base + 1) ? -1 : PG_GETARG_INT32(base + 1);
	r->kind = path_option(text_to_cstring(PG_GETARG_TEXT_PP(base + 2)),
						  kinds, lengthof(kinds), "search");
	r->mode = path_option(text_to_cstring(PG_GETARG_TEXT_PP(base + 3)),
						  modes, lengthof(modes), "path mode");
	r->direction = sequence ? GGC_DIR_BOTH :
		path_option(text_to_cstring(PG_GETARG_TEXT_PP(base + 4)),
					dirs, lengthof(dirs), "direction");
	r->k = PG_GETARG_INT32(base + (sequence ? 4 : 5));

	if (r->min_depth < 0 || (!PG_ARGISNULL(base + 1) && r->max_depth < r->min_depth))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invalid graph path length range")));
	if (r->k < 1 ||
		(r->k != 1 && r->kind != GGC_SEARCH_SHORTEST_K &&
		 r->kind != GGC_SEARCH_SHORTEST_GROUPS))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("graph path count must be positive and can vary only for shortest_k or shortest_groups")));
	if (r->max_depth < 0 && r->mode == GGC_MODE_WALK &&
		r->kind == GGC_SEARCH_PATHS)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("this walk search requires a finite maximum number of hops")));
}

/* An absent filter allows all keys. An empty filter allows no keys. */
static HTAB *
path_filter(ArrayType *array, Size budget)
{
	HASHCTL		ctl = {0};
	HTAB	   *ids;
	ArrayIterator it;
	Datum		item;
	bool		isnull;

	ctl.keysize = ctl.entrysize = sizeof(int64);
	ctl.hcxt = CurrentMemoryContext;
	ids = hash_create("graph path prefilter", 32, &ctl,
					  HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	it = array_create_iterator(array, 0, NULL);
	while (array_iterate(it, &item, &isnull))
	{
		int64		id;

		CHECK_FOR_INTERRUPTS();
		if (isnull)
			continue;
		id = DatumGetInt64(item);
		hash_search(ids, &id, HASH_ENTER, NULL);
		if (hash_get_num_entries(ids) > budget / 64)
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("graph path filter exceeds the memory budget")));
	}
	array_free_iterator(it);
	return ids;
}

static Datum
key_array(const int64 *ids, int count)
{
	Datum	   *items;

	if (!count)
		return PointerGetDatum(construct_empty_array(INT8OID));
	items = palloc_array(Datum, count);
	for (int i = 0; i < count; i++)
		items[i] = Int64GetDatum(ids[i]);
	return PointerGetDatum(construct_array_builtin(items, count, INT8OID));
}

/* The search uses opaque, invocation-local identity tokens. Return
 * the original keys and aliases, never an implementation token. */
static int64 *
decode_elements(GgcTraverseStore *store, bool edge, const int64 *tokens,
				int count, Datum *elements)
{
	int64	   *keys;
	Datum	   *names;

	if (!count)
	{
		*elements = PointerGetDatum(construct_empty_array(TEXTOID));
		return NULL;
	}
	keys = palloc_array(int64, count);
	names = palloc_array(Datum, count);
	for (int i = 0; i < count; i++)
	{
		const char *alias;

		CHECK_FOR_INTERRUPTS();
		keys[i] = GgcTraverseDecode(store, edge, tokens[i], &alias);
		names[i] = CStringGetTextDatum(alias);
	}
	*elements = PointerGetDatum(construct_array_builtin(names, count, TEXTOID));
	return keys;
}

static void
open_pattern(FunctionCallInfo fcinfo, GgcTraverseRequest *r, bool sequence)
{
	ArrayType  *array = PG_GETARG_ARRAYTYPE_P(1);
	Datum	   *items;
	bool	   *nulls;
	int			n;
	int			distinct = 0;
	int			offset = sequence ? 1 : 0;
	const char **aliases;

	if (ARR_NDIM(array) != 1 || ARR_DIMS(array)[0] <= 0 || ARR_DIMS(array)[0] > 64)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("expected a list of 1 to 64 graph edge elements")));
	deconstruct_array_builtin(array, TEXTOID, &items, &nulls, &n);
	aliases = palloc_array(const char *, n);
	if (sequence)
	{
		static const char *const dirs[] = {"out", "in", "both"};
		ArrayType  *directions = PG_GETARG_ARRAYTYPE_P(2);
		Datum	   *values;
		bool	   *missing;
		int			ndirs;

		if (ARR_NDIM(directions) != 1 || ARR_DIMS(directions)[0] != n)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("each graph sequence step requires one direction")));
		if (r->min_depth > INT_MAX / n || r->max_depth > INT_MAX / n)
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("graph repetition count exceeds the path length limit")));
		r->min_depth *= n;
		if (r->max_depth >= 0)
			r->max_depth *= n;
		deconstruct_array_builtin(directions, TEXTOID, &values, &missing, &ndirs);
		r->nsteps = n;
		r->steps = palloc_array(int, n);
		r->step_dirs = palloc_array(GgcSearchDir, n);
		for (int i = 0; i < ndirs; i++)
		{
			if (missing[i])
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("graph sequence direction must not be null")));
			r->step_dirs[i] = path_option(TextDatumGetCString(values[i]),
										 dirs, lengthof(dirs), "direction");
		}
	}
	for (int i = 0; i < n; i++)
	{
		const char *alias;
		int			index = distinct;

		if (nulls[i])
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("graph edge alias must not be null")));
		alias = TextDatumGetCString(items[i]);
		if (sequence)
		{
			for (index = 0; index < distinct; index++)
				if (strcmp(aliases[index], alias) == 0)
					break;
			r->steps[i] = index;
		}
		if (index == distinct)
			aliases[distinct++] = alias;
	}
	r->store = GgcTraverseOpenPattern(PG_GETARG_OID(0), aliases, distinct,
									 r->direction, r->budget);
	r->start = GgcTraverseBindVertex(r->store,
									 text_to_cstring(PG_GETARG_TEXT_PP(2 + offset)), r->start);
	if (r->has_target)
		r->target = GgcTraverseBindVertex(r->store,
										  text_to_cstring(PG_GETARG_TEXT_PP(4 + offset)), r->target);
}

/* Complete repetitions share a boundary vertex but never an edge slot. */
static Datum
path_groups(const int64 *keys, int depth, int stride, bool vertices)
{
	int			dims[2] = {depth / stride, stride + (int) vertices};
	int			lbs[2] = {1, 1};
	Datum	   *values;
	int			n = 0;

	if (!depth)
		return PointerGetDatum(construct_empty_array(INT8OID));
	values = palloc_array(Datum, ArrayGetNItems(2, dims));
	for (int i = 0; i < dims[0]; i++)
	{
		CHECK_FOR_INTERRUPTS();
		for (int j = 0; j < dims[1]; j++)
			values[n++] = Int64GetDatum(keys[i * stride + j]);
	}
	return PointerGetDatum(construct_md_array(values, NULL, 2, dims, lbs,
											 INT8OID, sizeof(int64), FLOAT8PASSBYVAL, TYPALIGN_DOUBLE));
}

static int64 *
reverse_keys(const int64 *keys, int n)
{
	int64	   *reversed = palloc_array(int64, Max(n, 1));

	for (int i = 0; i < n; i++)
		reversed[i] = keys[n - i - 1];
	return reversed;
}

static void
account_target(GgcTraverseRequest *r, int64 id, int depth)
{
	PathOutput *out = r->opaque;
	GraphTarget *v = hash_search(out->wanted, &id, HASH_FIND, NULL);

	if (!v)
		elog(ERROR, "unexpected graph target");
	if (v->source != out->source)
	{
		v->source = out->source;
		v->last_depth = -1;
		v->taken = 0;
	}
	if (v->taken >= r->k ||
		(r->kind == GGC_SEARCH_SHORTEST_GROUPS && depth == v->last_depth))
		return;
	v->last_depth = depth;
	if (++v->taken == r->k)
		out->remaining--;
}

static void
emit_path(GgcTraverseRequest *request, int depth,
		  const int64 *vertices, const int64 *edges)
{
	PathOutput *output = request->opaque;
	ReturnSetInfo *rs = output->rsinfo;
	Datum		values[9];
	bool		nulls[9] = {false};
	MemoryContext old;

	CHECK_FOR_INTERRUPTS();
	Assert(depth >= request->min_depth &&
		   (request->max_depth < 0 || depth <= request->max_depth));
	Assert(vertices[0] == request->start &&
		   (!request->has_target || vertices[depth] == request->target));
	old = MemoryContextSwitchTo(output->scratch);
	if (request->targets_done)
		account_target(request, vertices[depth], depth);
	if (output->reverse)
	{
		vertices = reverse_keys(vertices, depth + 1);
		edges = reverse_keys(edges, depth);
	}
	if (output->mixed)
	{
		vertices = decode_elements(request->store, false, vertices, depth + 1, &values[5]);
		edges = decode_elements(request->store, true, edges, depth, &values[6]);
	}
	values[0] = Int64GetDatum(vertices[0]);
	values[1] = Int64GetDatum(vertices[depth]);
	values[2] = Int32GetDatum(depth);
	values[3] = key_array(vertices, depth + 1);
	values[4] = key_array(edges, depth);
	if (request->nsteps)
	{
		Assert(depth % request->nsteps == 0);
		values[7] = path_groups(vertices, depth, request->nsteps, true);
		values[8] = path_groups(edges, depth, request->nsteps, false);
	}
	if (output->weighted)
		values[5] = Float8GetDatum(request->total_weight);
	tuplestore_putvalues(rs->setResult, rs->setDesc, values, nulls);
	MemoryContextSwitchTo(old);
	MemoryContextReset(output->scratch);
}

/* Per expression, never global. A lateral rescan may choose a different
 * search. EXPLAIN reports the aggregate, not just the final invocation. */
typedef struct GraphPathStats
{
	uint64		calls;
	uint64		missing;
	uint64		bidirectional;
	uint64		depth_first;
	uint64		merged;
	uint64		histories;
	uint64		pruned;
	uint64		unindexed;
	uint64		filtered;
	uint64		sequences;
	uint64		weighted;
	uint64		batches;
	uint64		reversed;
	uint64		pairs;
	uint64		shared;
	uint64		adjusted;
	uint64		probes;
} GraphPathStats;

void
GgcExplainGraphPaths(FmgrInfo *function, ExplainState *es)
{
	GraphPathStats *stats;

	if (!function || (function->fn_addr != pg_graph_paths &&
					  function->fn_addr != pg_graph_paths_filtered &&
					  function->fn_addr != pg_graph_paths_qual &&
					  function->fn_addr != pg_graph_pattern_paths &&
					  function->fn_addr != pg_graph_pattern_paths_qual &&
					  function->fn_addr != pg_graph_sequence_paths &&
					  function->fn_addr != pg_graph_batch_paths &&
					  function->fn_addr != pg_graph_weighted_path))
		return;
	ExplainPropertyText("Graph Search",
						function->fn_addr == pg_graph_weighted_path ? "Dijkstra" :
						function->fn_addr == pg_graph_batch_paths ? "costed batch traversal" :
						function->fn_addr == pg_graph_sequence_paths ? "ordered repetitions" :
						"runtime path selection", es);
	stats = function->fn_extra;
	if (!es->analyze || !stats)
		return;
	ExplainPropertyInteger("Graph Searches", NULL, stats->calls, es);
#define SHOW_PATH_COUNT(field, label) \
	do { if (stats->field) ExplainPropertyUInteger(label, NULL, stats->field, es); } while (0)
	SHOW_PATH_COUNT(missing, "Graph Missing Anchors");
	SHOW_PATH_COUNT(bidirectional, "Graph Bidirectional BFS");
	SHOW_PATH_COUNT(depth_first, "Graph Path DFS");
	SHOW_PATH_COUNT(merged, "Graph Layered BFS");
	SHOW_PATH_COUNT(histories, "Graph History BFS");
	SHOW_PATH_COUNT(filtered, "Graph Prefiltered Searches");
	SHOW_PATH_COUNT(pruned, "Graph Reverse Distance Searches");
	SHOW_PATH_COUNT(unindexed, "Graph Unindexed Searches");
	SHOW_PATH_COUNT(sequences, "Graph Repeated Sequences");
	SHOW_PATH_COUNT(weighted, "Graph Weighted Searches");
	SHOW_PATH_COUNT(batches, "Graph Batch Requests");
	SHOW_PATH_COUNT(reversed, "Graph Reversed Batches");
	SHOW_PATH_COUNT(pairs, "Graph Pair Searches");
	SHOW_PATH_COUNT(shared, "Graph Shared Searches");
	SHOW_PATH_COUNT(probes, "Graph Fanout Probes");
	SHOW_PATH_COUNT(adjusted, "Graph Fanout Adjustments");
#undef SHOW_PATH_COUNT
}

/* One independent search owns all its transient state. Keep the store,
 * snapshot, target set and output tuplestore across a batch. */
static void
run_search(GgcTraverseRequest *r, PathForm form, GraphPathStats *stats)
{
	MemoryContext old = MemoryContextSwitchTo(r->workspace);

	r->merged = false;
	r->reverse_map = NULL;
	r->feasible = NULL;
	if (!GgcTraverseIndexed(r->store, r->direction))
		stats->unindexed++;
	if (form == PATH_WEIGHTED)
	{
		GgcTraverseWeighted(r);
		stats->weighted++;
	}
	else if (!r->nsteps && GgcTraverseBidirectional(r))
		stats->bidirectional++;
	else
	{
		if ((form == PATH_SINGLE || form == PATH_BATCH) &&
			r->has_target && GgcPrepareDistancePruning(r))
			stats->pruned++;
		GgcTraverseRun(r);
		if (r->kind == GGC_SEARCH_PATHS)
			stats->depth_first++;
		else if (r->merged)
			stats->merged++;
		else
			stats->histories++;
	}
	MemoryContextSwitchTo(old);
	MemoryContextReset(r->workspace);
}

#include "graph_path_batch.inc"

static void
bind_filters(FunctionCallInfo fcinfo, GgcTraverseRequest *r, PathForm form,
			 GraphPathStats *stats)
{
	int			n = PG_NARGS();

	if (form == PATH_SINGLE && n == 12)
	{
		HTAB	   *vertices = PG_ARGISNULL(10) ? NULL :
			path_filter(PG_GETARG_ARRAYTYPE_P(10), r->budget);
		HTAB	   *edges = PG_ARGISNULL(11) ? NULL :
			path_filter(PG_GETARG_ARRAYTYPE_P(11), r->budget);

		GgcTraverseSetFilters(r->store, vertices, edges);
		if (vertices || edges)
			stats->filtered++;
	}
	else if (n != 10 && n != 12 && !PG_ARGISNULL(n - 1))
	{
		GgcTraverseSetQuals(r->store, PG_GETARG_JSONB_P(n - 1), r->budget);
		stats->filtered++;
	}
}

static Datum
search_graph_paths(FunctionCallInfo fcinfo, PathForm form)
{
	GraphPathStats *stats = fcinfo->flinfo->fn_extra;
	GgcTraverseRequest r = {0};
	PathOutput	out = {0};
	MemoryContext parent;
	MemoryContext query;
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;

	InitMaterializedSRF(fcinfo, rs && IsA(rs, ReturnSetInfo) && rs->expectedDesc ?
						MAT_SRF_USE_EXPECTED_DESC : 0);
	if (!stats)
	{
		stats = MemoryContextAllocZero(fcinfo->flinfo->fn_mcxt, sizeof(*stats));
		fcinfo->flinfo->fn_extra = stats;
	}
	stats->calls++;
	query = AllocSetContextCreate(CurrentMemoryContext, "Graph paths",
								  ALLOCSET_SMALL_SIZES);
	parent = MemoryContextSwitchTo(query);
	read_path_request(fcinfo, &r, form);
	r.budget = Min((Size) work_mem * 1024, MaxAllocSize);
	out.mixed = form == PATH_MIXED || form == PATH_SEQUENCE;
	out.weighted = form == PATH_WEIGHTED;
	if (out.mixed)
		open_pattern(fcinfo, &r, form == PATH_SEQUENCE);
	else
		r.store = GgcTraverseOpen(PG_GETARG_OID(0),
								  text_to_cstring(PG_GETARG_TEXT_PP(1)), r.direction, r.budget);
	bind_filters(fcinfo, &r, form, stats);
	if (out.weighted)
		GgcTraverseSetWeight(r.store, text_to_cstring(PG_GETARG_TEXT_PP(4)));
	if (r.nsteps)
		stats->sequences++;
	out.rsinfo = rs;
	out.scratch = AllocSetContextCreate(query, "Graph output row", ALLOCSET_SMALL_SIZES);
	r.workspace = AllocSetContextCreate(query, "Graph search state", ALLOCSET_SMALL_SIZES);
	r.opaque = &out;
	r.emit = emit_path;
	if (form == PATH_BATCH)
		run_batch(fcinfo, &r, stats);
	else if (GgcTraverseVertexExists(r.store, r.start) &&
			 (!r.has_target || GgcTraverseVertexExists(r.store, r.target)))
		run_search(&r, form, stats);
	else
		stats->missing++;
	GgcTraverseClose(r.store);
	MemoryContextSwitchTo(parent);
	MemoryContextDelete(query);
	PG_RETURN_NULL();
}

Datum
pg_graph_paths(PG_FUNCTION_ARGS)
{
	return search_graph_paths(fcinfo, PATH_SINGLE);
}

Datum
pg_graph_paths_filtered(PG_FUNCTION_ARGS)
{
	return search_graph_paths(fcinfo, PATH_SINGLE);
}

Datum
pg_graph_paths_qual(PG_FUNCTION_ARGS)
{
	return search_graph_paths(fcinfo, PATH_SINGLE);
}

Datum
pg_graph_pattern_paths(PG_FUNCTION_ARGS)
{
	return search_graph_paths(fcinfo, PATH_MIXED);
}

Datum
pg_graph_pattern_paths_qual(PG_FUNCTION_ARGS)
{
	return search_graph_paths(fcinfo, PATH_MIXED);
}

Datum
pg_graph_sequence_paths(PG_FUNCTION_ARGS)
{
	return search_graph_paths(fcinfo, PATH_SEQUENCE);
}

Datum
pg_graph_batch_paths(PG_FUNCTION_ARGS)
{
	return search_graph_paths(fcinfo, PATH_BATCH);
}

Datum
pg_graph_weighted_path(PG_FUNCTION_ARGS)
{
	return search_graph_paths(fcinfo, PATH_WEIGHTED);
}
