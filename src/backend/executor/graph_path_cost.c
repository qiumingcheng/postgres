/*-------------------------------------------------------------------------
 * graph_path_cost.c
 *    Price graph path functions and choose legal batch access strategies.
 *
 * The planner can inspect constant arguments but must not open arbitrary
 * graph tables on behalf of a function call. Use actual fanout only after
 * the executor has checked permissions and bound visible graph elements.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "catalog/pg_type_d.h"
#include "executor/graph_path_cost.h"
#include "executor/graph_traverse_qual.h"
#include "nodes/nodeFuncs.h"
#include "nodes/supportnodes.h"
#include "optimizer/optimizer.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"

void
GgcBatchEstimate(GgcTraverseRequest *r, GgcBatchCost *cost)
{
	GgcSearchDir reverse = r->direction == GGC_DIR_OUT ? GGC_DIR_IN :
		r->direction == GGC_DIR_IN ? GGC_DIR_OUT : GGC_DIR_BOTH;

	GgcTraverseEstimate(r->store, r->direction, &cost->vertices, &cost->edges,
						&cost->forward, &cost->backward);
	cost->vertices = Max(cost->vertices, 1.0);
	cost->edges = Max(cost->edges, 1.0);
	cost->forward_index = GgcTraverseIndexed(r->store, r->direction);
	cost->backward_index = GgcTraverseIndexed(r->store, reverse);
}

/* Cap the estimation loop, never the actual traversal. For a typical
 * shortest path, saturation at |V| is an upper bound on the merged frontier.
 * A history-sensitive search can cost more, so this remains an estimate. */
static double
search_work(const GgcBatchCost *cost, double fanout, int depth, bool indexed)
{
	double		total = 0;
	double		frontier = 1.0;
	double		probe = indexed ? random_page_cost + cpu_index_tuple_cost :
		seq_page_cost + cost->edges * cpu_tuple_cost;

	for (int i = 0; i < Min(depth, 32); i++)
	{
		total += frontier * (probe + fanout * cpu_tuple_cost);
		frontier = Min(cost->vertices, frontier * fanout);
	}
	return total;
}

GgcBatchRoute
GgcBatchChoose(const GgcTraverseRequest *r, const GgcBatchCost *cost,
			   int starts, int targets, bool allow_reverse)
{
	double		f = Max(cost->forward, 0.0);
	double		b = Max(cost->backward, 0.0);
	double		growth = Max(2.0, sqrt(f * b));
	int			depth = Max(1, (int) ceil(log(cost->vertices) / log(growth)));
	double		best;
	GgcBatchRoute choice = GGC_BATCH_FORWARD;

	Assert(starts > 0 && targets > 0);
	if (r->kind == GGC_SEARCH_PATHS && r->max_depth >= 0)
		depth = r->max_depth;
	else
	{
		depth = Max(depth, r->min_depth);
		if (r->max_depth >= 0)
			depth = Min(depth, r->max_depth);
	}
	best = starts * search_work(cost, f, depth, cost->forward_index);
	if (allow_reverse)
	{
		double		back = targets * search_work(cost, b, depth, cost->backward_index);

		if (back < best)
		{
			choice = GGC_BATCH_REVERSE;
			best = back;
		}
	}
	/* Grouping avoids repeated expansion. Point pairs can instead stop
	 * at a meeting vertex, but only for selectors supported on both sides.
	 * One extra probe per pair models the cost of initializing both fronts. */
	if (r->kind != GGC_SEARCH_PATHS && r->min_depth <= 1 && r->k == 1 &&
		cost->forward_index && cost->backward_index && depth >= 2)
	{
		double		left = search_work(cost, f, (depth + 1) / 2, true);
		double		right = search_work(cost, b, depth / 2, true);
		double		pairs = (double) starts * targets * (left + right + random_page_cost);

		if (pairs < best)
			choice = GGC_BATCH_PAIRS;
	}
	return choice;
}

/* A NULL array of targets means all destinations. Unknown list parameters
 * retain the default function estimate. */
static double
batch_size(PlannerInfo *root, Node *arg)
{
	Const	   *value;
	ArrayType  *a;

	if (arg && !IsA(arg, Const))
		arg = estimate_expression_value(root, arg);
	if (!arg || !IsA(arg, Const))
		return -1;
	value = (Const *) arg;
	if (value->constisnull || value->consttype != INT8ARRAYOID)
		return -1;
	a = DatumGetArrayTypeP(value->constvalue);
	return ArrayGetNItems(ARR_NDIM(a), ARR_DIMS(a));
}

Datum
pg_graph_paths_support(PG_FUNCTION_ARGS)
{
	Node	   *raw = (Node *) PG_GETARG_POINTER(0);
	SupportRequestRows *req;
	List	   *args;
	Node	   *target;
	Node	   *kind;
	int			base;
	double		pairs = 1;
	char	   *value;

	if (IsA(raw, SupportRequestCost))
	{
		SupportRequestCost *cost = (SupportRequestCost *) raw;
		double		starts;
		double		targets;

		if (!cost->root || !cost->node || !IsA(cost->node, FuncExpr) ||
			cost->funcid != F_GRAPH_BATCH_PATHS)
			PG_RETURN_POINTER(NULL);
		args = ((FuncExpr *) cost->node)->args;
		if (list_length(args) != 11)
			PG_RETURN_POINTER(NULL);
		starts = batch_size(cost->root, lthird(args));
		targets = batch_size(cost->root, lfourth(args));
		if (starts < 0)
			PG_RETURN_POINTER(NULL);
		/* Charge traversal per distinct expansion, not per returned row.
		 * Use the ordinary function cost as the one-source baseline. */
		cost->startup = 0;
		cost->per_tuple = cpu_operator_cost *
			(100 * Max(1.0, targets < 0 ? starts : Min(starts, targets)) +
			 starts + Max(targets, 0.0));
		PG_RETURN_POINTER(cost);
	}
	if (!IsA(raw, SupportRequestRows))
		PG_RETURN_POINTER(NULL);
	req = (SupportRequestRows *) raw;
	if (!req->root || !req->node || !IsA(req->node, FuncExpr))
		PG_RETURN_POINTER(NULL);
	args = ((FuncExpr *) req->node)->args;
	if (list_length(args) < 7)
		PG_RETURN_POINTER(NULL);
	base = req->funcid == F_GRAPH_SEQUENCE_PATHS ? 7 :
		exprType(lsecond(args)) == TEXTARRAYOID ? 6 : 4;
	target = estimate_expression_value(req->root, list_nth(args, base - 1));
	if (!IsA(target, Const) || ((Const *) target)->constisnull)
		PG_RETURN_POINTER(NULL);
	if (req->funcid == F_GRAPH_WEIGHTED_PATH)
	{
		req->rows = 1;
		PG_RETURN_POINTER(req);
	}
	if (req->funcid == F_GRAPH_BATCH_PATHS)
	{
		double		starts = batch_size(req->root, lthird(args));
		double		ends = batch_size(req->root, target);

		if (starts < 0 || ends < 0)
			PG_RETURN_POINTER(NULL);
		pairs = Max(1.0, starts * ends);
	}
	if (list_length(args) <= base + 2)
		PG_RETURN_POINTER(NULL);
	kind = estimate_expression_value(req->root, list_nth(args, base + 2));
	if (!IsA(kind, Const) || ((Const *) kind)->constisnull ||
		((Const *) kind)->consttype != TEXTOID)
		PG_RETURN_POINTER(NULL);
	value = TextDatumGetCString(((Const *) kind)->constvalue);
	if (pg_strcasecmp(value, "shortest") == 0 ||
		pg_strcasecmp(value, "reachable") == 0)
		req->rows = pairs;
	else if (pg_strcasecmp(value, "shortest_k") == 0)
	{
		int			karg = base + (req->funcid == F_GRAPH_SEQUENCE_PATHS ? 4 : 5);
		Node	   *k;

		if (list_length(args) <= karg)
			PG_RETURN_POINTER(NULL);
		k = estimate_expression_value(req->root, list_nth(args, karg));

		if (!IsA(k, Const) || ((Const *) k)->constisnull ||
			((Const *) k)->consttype != INT4OID)
			PG_RETURN_POINTER(NULL);
		req->rows = pairs * Max(1, DatumGetInt32(((Const *) k)->constvalue));
	}
	else
		PG_RETURN_POINTER(NULL);
	PG_RETURN_POINTER(req);
}
