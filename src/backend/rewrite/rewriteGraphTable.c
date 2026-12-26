/*-------------------------------------------------------------------------
 *
 * rewriteGraphTable.c
 *		Support for rewriting GRAPH_TABLE clauses.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/rewrite/rewriteGraphTable.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/sysattr.h"
#include "access/table.h"
#include "access/htup_details.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_propgraph_element.h"
#include "catalog/pg_propgraph_element_label.h"
#include "catalog/pg_propgraph_label.h"
#include "catalog/pg_propgraph_label_property.h"
#include "catalog/pg_propgraph_property.h"
#include "catalog/pg_type_d.h"
#include "commands/defrem.h"
#include "miscadmin.h"
#include "nodes/graphnodes.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/analyze.h"
#include "parser/parse_collate.h"
#include "parser/parse_func.h"
#include "parser/parse_node.h"
#include "parser/parse_oper.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "parser/parse_graphtable.h"
#include "rewrite/rewriteGraphTable.h"
#include "rewrite/rewriteHandler.h"
#include "rewrite/rewriteManip.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/ruleutils.h"
#include "utils/syscache.h"


/*
 * One factor per named binding across the whole MATCH, including cycles
 * and shared vertices of different paths.  Anonymous occurrences are distinct.
 */
struct path_factor
{
	GraphElementPatternKind kind;
	const char *variable;
	Node	   *labelexpr;
	Node	   *whereClause;
	int			factorpos;		/* Position of this path factor in the list of
								 * path factors representing a given path
								 * pattern. */
	List	   *labeloids;		/* OIDs of all the labels referenced in
								 * labelexpr. */
	/* Links to adjacent vertex path factors if this is an edge path factor. */
	struct path_factor *src_pf;
	struct path_factor *dest_pf;
};

/*
 * Represents one property graph element (vertex or edge) in the path.
 *
 * Label expression in an element pattern resolves into a set of elements. We
 * create one path_element object for each of those elements.
 */
struct path_element
{
	/* Path factor from which this element is derived. */
	struct path_factor *path_factor;
	Oid			elemoid;
	Oid			reloid;
	/* Source and destination vertex elements for an edge element. */
	Oid			srcvertexid;
	Oid			destvertexid;
	/* Source and destination conditions for an edge element. */
	List	   *src_quals;
	List	   *dest_quals;
};

static Node *replace_property_refs(Oid propgraphid, Node *node, const List *mappings);
static List *build_edge_vertex_link_quals(HeapTuple edgetup, int edgerti, int refrti, Oid refid, AttrNumber catalog_key_attnum, AttrNumber catalog_ref_attnum, AttrNumber catalog_eqop_attnum);
static List *generate_queries_for_graph_pattern(RangeTblEntry *rte);
static Query *generate_query_for_graph_path(RangeTblEntry *rte, List *graph_path);
static Node *generate_setop_from_pathqueries(List *pathqueries, List **rtable, List **targetlist);
static List *generate_queries_for_path_pattern_recurse(RangeTblEntry *rte, List *pathqueries, List *cur_path, List *path_elem_lists, int elempos, int *prefix_budget);
static Query *generate_query_for_empty_path_pattern(RangeTblEntry *rte);
static Query *generate_union_from_pathqueries(List **pathqueries);
static List *get_path_elements_for_path_factor(Oid propgraphid, struct path_factor *pf);
static bool is_property_associated_with_label(Oid labeloid, Oid propoid);
static Node *get_element_property_expr(Oid elemoid, Oid propoid, int rtindex);
static GgcFixedProgram *build_pgq_fixed_program(RangeTblEntry *rte,
										 List *graph_path, Query *path_query);

/*
 * Convert GRAPH_TABLE clause into a subquery using relational
 * operators.
 */
Query *
rewriteGraphTable(Query *parsetree, int rt_index)
{
	RangeTblEntry *rte;
	Query	   *graph_table_query;
	List	   *pathqueries;

	rte = rt_fetch(rt_index, parsetree->rtable);

	pathqueries = generate_queries_for_graph_pattern(rte);
	graph_table_query = generate_union_from_pathqueries(&pathqueries);

	AcquireRewriteLocks(graph_table_query, true, false);

	rte->rtekind = RTE_SUBQUERY;
	rte->subquery = graph_table_query;
	rte->lateral = true;

	/*
	 * Reset no longer applicable fields, to appease
	 * WRITE_READ_PARSE_PLAN_TREES.
	 */
	rte->graph_pattern = NULL;
	rte->graph_table_columns = NIL;

	return parsetree;
}

/*
 * Merge one path into the graph pattern's factor list.  Reset adjacency at
 * each comma, but keep the same factors (and hence the same RT indexes)
 * for named variables, regardless of where each path starts or ends.
 */
static List *
collect_path_factors(List *path_factors, List *path_pattern)
{
	struct path_factor *prev_pf = NULL;

	Assert(list_length(path_pattern) > 0);

	/*
	 * Create a list of path factors representing the given path pattern
	 * linking edge path factors to their adjacent vertex path factors.
	 *
	 * While doing that merge element patterns with the same variable name
	 * into a single path_factor.
	 */
	foreach_node(GraphElementPattern, gep, path_pattern)
	{
		struct path_factor *pf = NULL;

		/*
		 * Unsupported conditions should have been caught by the parser
		 * itself. We have corresponding Asserts here to document the
		 * assumptions in this code.
		 */
		Assert(gep->kind == VERTEX_PATTERN || IS_EDGE_PATTERN(gep->kind));
		Assert(!gep->quantifier);

		foreach_ptr(struct path_factor, other, path_factors)
		{
			if (gep->variable && other->variable &&
				strcmp(gep->variable, other->variable) == 0)
			{
				if (other->kind != gep->kind)
					ereport(ERROR,
							(errcode(ERRCODE_WRONG_OBJECT_TYPE),
							 errmsg("element patterns with same variable name \"%s\" but different element pattern types",
									gep->variable)));

				/*
				 * If both the element patterns have label expressions, they
				 * need to be conjuncted, which is not supported right now.
				 *
				 * However, an empty label expression means all labels.
				 * Conjunction of any label expression with all labels is the
				 * expression itself. Hence if only one of the two element
				 * patterns has a label expression use that expression.
				 */
				if (!other->labelexpr)
					other->labelexpr = gep->labelexpr;
				else if (gep->labelexpr && !equal(other->labelexpr, gep->labelexpr))
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("element patterns with same variable name \"%s\" but different label expressions are not supported",
									gep->variable)));

				/*
				 * If two element patterns have the same variable name, they
				 * represent the same set of graph elements and hence are
				 * constrained by conditions from both the element patterns.
				 */
				if (!other->whereClause)
					other->whereClause = gep->whereClause;
				else if (gep->whereClause)
					other->whereClause = (Node *) makeBoolExpr(AND_EXPR,
															   list_make2(other->whereClause, gep->whereClause),
															   -1);
				pf = other;
				break;
			}
		}

		if (!pf)
		{
			pf = palloc0_object(struct path_factor);
			pf->factorpos = list_length(path_factors);
			pf->kind = gep->kind;
			pf->labelexpr = gep->labelexpr;
			pf->variable = gep->variable;
			pf->whereClause = gep->whereClause;

			path_factors = lappend(path_factors, pf);
		}

		/*
		 * Setup links to the previous path factor in the path.
		 *
		 * If the previous path factor represents an edge, this path factor
		 * represents an adjacent vertex; the source vertex for an edge
		 * pointing left or the destination vertex for an edge pointing right.
		 * If this path factor represents an edge, the previous path factor
		 * represents an adjacent vertex; source vertex for an edge pointing
		 * right or the destination vertex for an edge pointing left.
		 *
		 * Edge pointing in any direction is treated similar to that pointing
		 * in right direction here.  When constructing a query in
		 * generate_query_for_graph_path(), we will try links in both the
		 * directions.
		 *
		 * If multiple edge patterns share the same variable name, they
		 * constrain the adjacent vertex patterns since an edge can connect
		 * only one pair of vertices. These adjacent vertex patterns need to
		 * be merged even though they have different variables. Such element
		 * patterns form a walk of graph where vertex and edges are repeated.
		 * For example, in (a)-[b]->(c)<-[b]-(d), (a) and (d) represent the
		 * same vertex element. This is slightly harder to implement and
		 * probably less useful. Hence not supported for now.
		 */
		if (prev_pf)
		{
			if (prev_pf->kind == EDGE_PATTERN_RIGHT || prev_pf->kind == EDGE_PATTERN_ANY)
			{
				Assert(!IS_EDGE_PATTERN(pf->kind));
				if (prev_pf->dest_pf && prev_pf->dest_pf != pf)
					ereport(ERROR,
							errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
							errmsg("an edge cannot connect more than two vertices even in a cyclic pattern"));
				prev_pf->dest_pf = pf;
			}
			else if (prev_pf->kind == EDGE_PATTERN_LEFT)
			{
				Assert(!IS_EDGE_PATTERN(pf->kind));
				if (prev_pf->src_pf && prev_pf->src_pf != pf)
					ereport(ERROR,
							errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
							errmsg("an edge cannot connect more than two vertices even in a cyclic pattern"));
				prev_pf->src_pf = pf;
			}
			else
			{
				Assert(prev_pf->kind == VERTEX_PATTERN);
				Assert(IS_EDGE_PATTERN(pf->kind));
			}

			if (pf->kind == EDGE_PATTERN_RIGHT || pf->kind == EDGE_PATTERN_ANY)
			{
				Assert(!IS_EDGE_PATTERN(prev_pf->kind));
				if (pf->src_pf && pf->src_pf != prev_pf)
					ereport(ERROR,
							errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
							errmsg("an edge cannot connect more than two vertices even in a cyclic pattern"));
				pf->src_pf = prev_pf;
			}
			else if (pf->kind == EDGE_PATTERN_LEFT)
			{
				Assert(!IS_EDGE_PATTERN(prev_pf->kind));
				if (pf->dest_pf && pf->dest_pf != prev_pf)
					ereport(ERROR,
							errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
							errmsg("an edge cannot connect more than two vertices even in a cyclic pattern"));
				pf->dest_pf = prev_pf;
			}
			else
			{
				Assert(pf->kind == VERTEX_PATTERN);
				Assert(IS_EDGE_PATTERN(prev_pf->kind));
			}
		}

		prev_pf = pf;
	}

	return path_factors;
}

/*
 * Bound both independent sources of fanout.  Even a single fixed length
 * can produce many label combinations, most of them possibly incompatible.
 * Only quantified patterns pay these limits.
 */
#define MAX_EDGE_REPETITIONS    8
#define MAX_LENGTH_COMBINATIONS 32
#define MAX_QUANTIFIED_QUERIES  128
#define MAX_QUANTIFIED_PREFIXES 8192

/* Return zero for the ordinary, unquantified case. */
static int
count_graph_lengths(List *patterns)
{
	int			count = 0;

	foreach_node(List, path, patterns)
	{
		foreach_node(GraphElementPattern, gep, path)
		{
			int			lower;
			int			upper;
			int			width;

			if (!gep->quantifier)
				continue;
			lower = linitial_int(gep->quantifier);
			upper = lsecond_int(gep->quantifier);
			Assert(IS_EDGE_PATTERN(gep->kind) && gep->labelexpr &&
				   !gep->variable && !gep->whereClause);
			Assert(lower >= 1 && lower <= upper);
			if (upper > MAX_EDGE_REPETITIONS)
				ereport(ERROR,
						(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						 errmsg("quantified edge exceeds the limit of %d hops",
								MAX_EDGE_REPETITIONS),
						 errhint("Use graph_paths for longer traversals.")));
			width = upper - lower + 1;
			if (count > MAX_LENGTH_COMBINATIONS / width)
				ereport(ERROR,
						(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						 errmsg("too many length combinations in quantified graph pattern")));
			count = Max(count, 1) * width;
		}
	}
	return count;
}

/*
 * Each quantifier consumes one digit of the combination number, in its
 * own radix.  Do not touch the parsed pattern: stored views and other
 * arms of the UNION still need the original ranges and expressions.
 * Implicit vertices carry no label restriction.  Their identities come
 * from the adjacent edge elements, not the labels of the two endpoints.
 */
static List *
expand_graph_lengths(List *path, int *combination)
{
	List	   *expanded = NIL;

	foreach_node(GraphElementPattern, gep, path)
	{
		int			lower;
		int			width;
		int			hops;

		if (!gep->quantifier)
		{
			expanded = lappend(expanded, gep);
			continue;
		}
		lower = linitial_int(gep->quantifier);
		width = lsecond_int(gep->quantifier) - lower + 1;
		hops = lower + *combination % width;
		*combination /= width;

		for (int i = 0; i < hops; i++)
		{
			GraphElementPattern *edge = makeNode(GraphElementPattern);

			if (i > 0)
			{
				GraphElementPattern *vertex = makeNode(GraphElementPattern);

				vertex->kind = VERTEX_PATTERN;
				vertex->location = gep->location;
				expanded = lappend(expanded, vertex);
			}
			edge->kind = gep->kind;
			edge->labelexpr = gep->labelexpr;
			edge->location = gep->location;
			expanded = lappend(expanded, edge);
		}
	}
	return expanded;
}

/*
 * Enumerate one catalog element per factor, not per occurrence.  Thus a
 * shared vertex must match the same element even if two vertex tables have
 * overlapping key values.  generate_query_for_graph_path() checks every
 * edge's endpoints and joins the corresponding relations by their keys.
 * Disjoint paths form a cross product, subject to the graph WHERE clause.
 * Keep all successful combinations with UNION ALL, or emit an empty query
 * only if no length or label combination can satisfy the graph pattern.
 */
static List *
generate_queries_for_graph_pattern(RangeTblEntry *rte)
{
	List	   *patterns = rte->graph_pattern->path_pattern_list;
	List	   *pathqueries = NIL;
	int			lengths = count_graph_lengths(patterns);
	int			budget = MAX_QUANTIFIED_PREFIXES;

	Assert(patterns != NIL);
	for (int i = 0; i < Max(lengths, 1); i++)
	{
		int			combination = i;
		List	   *path_elem_lists = NIL;
		List	   *path_factors = NIL;

		foreach_node(List, path, patterns)
		{
			List	   *fixed = lengths ? expand_graph_lengths(path, &combination) : path;

			path_factors = collect_path_factors(path_factors, fixed);
		}
		Assert(combination == 0);
		/* Resolve labels only after all shared bindings have been linked. */
		foreach_ptr(struct path_factor, pf, path_factors)
			path_elem_lists = lappend(path_elem_lists,
									  get_path_elements_for_path_factor(rte->relid, pf));

		pathqueries = generate_queries_for_path_pattern_recurse(rte, pathqueries,
																NIL, path_elem_lists, 0,
																lengths ? &budget : NULL);
	}
	if (!pathqueries)
		pathqueries = list_make1(generate_query_for_empty_path_pattern(rte));

	return pathqueries;
}

/*
 * Discard impossible multi-path label combinations before enumerating the
 * remaining factors or allocating any query RTEs.  Factors are ordered by
 * first occurrence.  The vertex preceding an edge is therefore already
 * bound, and the other vertex is either bound too or is the very next
 * factor.  Only that edge can gain a new endpoint when adding a vertex.
 *
 * Compare catalog element OIDs, never table OIDs or data keys.  Keep both
 * orientations possible until both endpoints of an undirected edge are
 * known.  The complete query still builds and checks all join conditions.
 */
static bool
path_prefix_matches(List *prefix)
{
	int			n = list_length(prefix);
	struct path_element *edge = llast(prefix);
	struct path_factor *pf;
	struct path_element *src;
	struct path_element *dest;

	if (edge->path_factor->kind == VERTEX_PATTERN)
	{
		if (n == 1)
			return true;
		edge = list_nth(prefix, n - 2);
		if (edge->path_factor->kind == VERTEX_PATTERN)
			return true;
	}

	pf = edge->path_factor;
	Assert(IS_EDGE_PATTERN(pf->kind));
	src = pf->src_pf->factorpos < n ? list_nth(prefix, pf->src_pf->factorpos) : NULL;
	dest = pf->dest_pf->factorpos < n ? list_nth(prefix, pf->dest_pf->factorpos) : NULL;
	Assert(src || dest);

	return ((!src || src->elemoid == edge->srcvertexid) &&
			(!dest || dest->elemoid == edge->destvertexid)) ||
		(pf->kind == EDGE_PATTERN_ANY &&
		 (!src || src->elemoid == edge->destvertexid) &&
		 (!dest || dest->elemoid == edge->srcvertexid));
}

/*
 * Recursive workhorse function of generate_queries_for_graph_pattern().
 *
 * `elempos` is the position of the next element being added in the path being
 * built.
 */
static List *
generate_queries_for_path_pattern_recurse(RangeTblEntry *rte, List *pathqueries, List *cur_path, List *path_elem_lists, int elempos, int *prefix_budget)
{
	List	   *path_elems = list_nth_node(List, path_elem_lists, elempos);
	bool		multipath = list_length(rte->graph_pattern->path_pattern_list) > 1;

	/* Guard against stack overflow due to complex path patterns. */
	check_stack_depth();

	foreach_ptr(struct path_element, pe, path_elems)
	{
		/* Update current path being built with current element. */
		cur_path = lappend(cur_path, pe);

		if (multipath || prefix_budget)
		{
			CHECK_FOR_INTERRUPTS();
			if (prefix_budget && --(*prefix_budget) < 0)
				ereport(ERROR,
						(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						 errmsg("too many label combinations in quantified graph pattern")));
			if (!path_prefix_matches(cur_path))
			{
				cur_path = list_delete_last(cur_path);
				continue;
			}
		}

		/*
		 * If this is the last element in the path, generate query for the
		 * completed path. Else recurse processing the next element.
		 */
		if (list_length(path_elem_lists) == list_length(cur_path))
		{
			Query	   *pathquery;

			Assert(elempos == list_length(path_elem_lists) - 1);
			if (prefix_budget && list_length(pathqueries) >= MAX_QUANTIFIED_QUERIES)
				ereport(ERROR,
						(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						 errmsg("too many query branches in quantified graph pattern")));
			pathquery = generate_query_for_graph_path(rte, cur_path);
			if (pathquery)
				pathqueries = lappend(pathqueries, pathquery);
		}
		else
			pathqueries = generate_queries_for_path_pattern_recurse(rte, pathqueries,
																	cur_path,
																	path_elem_lists,
																	elempos + 1, prefix_budget);
		/* Make way for the next element at the same position. */
		cur_path = list_delete_last(cur_path);
	}

	return pathqueries;
}

/*
 * Construct a query representing given graph path.
 *
 * The query contains:
 *
 * 1. targetlist corresponding to the COLUMNS clause of GRAPH_TABLE clause
 *
 * 2. quals corresponding to the WHERE clause of individual elements, WHERE
 * clause in GRAPH_TABLE clause and quals representing edge-vertex links.
 *
 * 3. fromlist containing all elements in the path
 *
 * The collations of property expressions are obtained from the catalog. The
 * collations of expressions in COLUMNS and WHERE clauses are assigned before
 * rewriting the graph table.  The collations of the edge-vertex link quals are
 * assigned when crafting those quals. Thus everything in the query that requires
 * collation assignment has been taken care of already. No separate collation
 * assignment is required in this function.
 *
 * More details in the prologue of generate_queries_for_graph_pattern().
 */
static Query *
generate_query_for_graph_path(RangeTblEntry *rte, List *graph_path)
{
	Query	   *path_query = makeNode(Query);
	List	   *fromlist = NIL;
	List	   *qual_exprs = NIL;
	List	   *vars;

	path_query->commandType = CMD_SELECT;

	foreach_ptr(struct path_element, pe, graph_path)
	{
		struct path_factor *pf = pe->path_factor;
		RangeTblRef *rtr;
		Relation	rel;
		ParseNamespaceItem *pni;

		Assert(pf->kind == VERTEX_PATTERN || IS_EDGE_PATTERN(pf->kind));

		/* Add conditions representing edge connections. */
		if (IS_EDGE_PATTERN(pf->kind))
		{
			struct path_element *src_pe;
			struct path_element *dest_pe;
			Expr	   *edge_qual = NULL;

			Assert(pf->src_pf && pf->dest_pf);
			src_pe = list_nth(graph_path, pf->src_pf->factorpos);
			dest_pe = list_nth(graph_path, pf->dest_pf->factorpos);

			/* Make sure that the links of adjacent vertices are correct. */
			Assert(pf->src_pf == src_pe->path_factor &&
				   pf->dest_pf == dest_pe->path_factor);

			if (src_pe->elemoid == pe->srcvertexid &&
				dest_pe->elemoid == pe->destvertexid)
				edge_qual = makeBoolExpr(AND_EXPR,
										 list_concat(copyObject(pe->src_quals),
													 copyObject(pe->dest_quals)),
										 -1);

			/*
			 * An edge pattern in any direction matches edges in both
			 * directions, try swapping source and destination. When the
			 * source and destination is the same vertex table, quals
			 * corresponding to either direction may get satisfied. Hence OR
			 * the quals corresponding to both the directions.
			 */
			if (pf->kind == EDGE_PATTERN_ANY &&
				dest_pe->elemoid == pe->srcvertexid &&
				src_pe->elemoid == pe->destvertexid)
			{
				List	   *src_quals = copyObject(pe->dest_quals);
				List	   *dest_quals = copyObject(pe->src_quals);
				Expr	   *rev_edge_qual;

				/* Swap the source and destination varnos in the quals. */
				ChangeVarNodes((Node *) dest_quals, pe->path_factor->src_pf->factorpos + 1,
							   pe->path_factor->dest_pf->factorpos + 1, 0);
				ChangeVarNodes((Node *) src_quals, pe->path_factor->dest_pf->factorpos + 1,
							   pe->path_factor->src_pf->factorpos + 1, 0);

				rev_edge_qual = makeBoolExpr(AND_EXPR, list_concat(src_quals, dest_quals), -1);
				if (edge_qual)
					edge_qual = makeBoolExpr(OR_EXPR, list_make2(edge_qual, rev_edge_qual), -1);
				else
					edge_qual = rev_edge_qual;
			}

			/*
			 * If the given edge element does not connect the adjacent vertex
			 * elements in this path, the path is broken. Abandon this path as
			 * it won't return any rows.
			 */
			if (edge_qual == NULL)
				return NULL;

			qual_exprs = lappend(qual_exprs, edge_qual);
		}
		else
			Assert(!pe->src_quals && !pe->dest_quals);

		/*
		 * Create RangeTblEntry for this element table.
		 *
		 * SQL/PGQ standard (Ref. Section 11.19, Access rule 2 and General
		 * rule 4) does not specify whose access privileges to use when
		 * accessing the element tables: property graph owner's or current
		 * user's. It is safer to use current user's privileges to avoid
		 * unprivileged data access through a property graph. This is inline
		 * with the views being security_invoker by default.
		 */
		rel = table_open(pe->reloid, AccessShareLock);
		pni = addRangeTableEntryForRelation(make_parsestate(NULL), rel, AccessShareLock,
											NULL, true, false);
		table_close(rel, NoLock);
		path_query->rtable = lappend(path_query->rtable, pni->p_rte);
		path_query->rteperminfos = lappend(path_query->rteperminfos, pni->p_perminfo);
		pni->p_rte->perminfoindex = list_length(path_query->rteperminfos);
		rtr = makeNode(RangeTblRef);
		rtr->rtindex = list_length(path_query->rtable);
		fromlist = lappend(fromlist, rtr);

		/*
		 * Make sure that the assumption mentioned in create_pe_for_element()
		 * holds true; that the elements' RangeTblEntrys are added in the
		 * order in which their respective path factors appear in the list of
		 * path factors representing the path pattern.
		 */
		Assert(pf->factorpos + 1 == rtr->rtindex);

		if (pf->whereClause)
		{
			Node	   *tr;

			tr = replace_property_refs(rte->relid, pf->whereClause, list_make1(pe));

			qual_exprs = lappend(qual_exprs, tr);
		}
	}

	if (rte->graph_pattern->whereClause)
	{
		Node	   *path_quals = replace_property_refs(rte->relid,
													   (Node *) rte->graph_pattern->whereClause,
													   graph_path);

		qual_exprs = lappend(qual_exprs, path_quals);
	}

	path_query->jointree = makeFromExpr(fromlist,
										qual_exprs ? (Node *) makeBoolExpr(AND_EXPR, qual_exprs, -1) : NULL);

	/* Construct query targetlist from COLUMNS specification of GRAPH_TABLE. */
	path_query->targetList = castNode(List,
									  replace_property_refs(rte->relid,
															(Node *) rte->graph_table_columns,
															graph_path));
	/*
	 * COLUMNS expressions were transformed in the enclosing ParseState, but
	 * now belong to this query level.  In particular, a retained graph region
	 * must get its own ProjectSet instead of evaluating an SRF as a scalar
	 * CustomScan projection.  Do not rely on subquery pull-up to repair this.
	 */
	path_query->hasTargetSRFs = expression_returns_set((Node *) path_query->targetList);

	/*
	 * Mark the columns being accessed in the path query as requiring SELECT
	 * privilege. Any lateral columns should have been handled when the
	 * corresponding ColumnRefs were transformed. Ignore those here.
	 */
	vars = pull_vars_of_level((Node *) list_make2(qual_exprs, path_query->targetList), 0);
	foreach_node(Var, var, vars)
	{
		RTEPermissionInfo *perminfo = getRTEPermissionInfo(path_query->rteperminfos,
														   rt_fetch(var->varno, path_query->rtable));

		/* Must offset the attnum to fit in a bitmapset */
		perminfo->selectedCols = bms_add_member(perminfo->selectedCols,
												var->varattno - FirstLowInvalidHeapAttributeNumber);
	}

	/*
	 * Preserve a fixed, pointer-free PGQ provenance before rewriteGraphTable()
	 * clears the parser-only GraphPattern.  Failure to prove a complete mapping
	 * leaves the relational query untouched and simply omits the alternative.
	 */
	path_query->graph_program = build_pgq_fixed_program(rte, graph_path,
												 path_query);
	path_query->graph_program_disabled = path_query->graph_program == NULL;

	return path_query;
}

static GgcProviderIdentity *
make_pgq_provider_identity(uint32 kind, const char *name)
{
	GgcProviderIdentity *identity = makeNode(GgcProviderIdentity);

	identity->struct_size = sizeof(GgcProviderIdentity);
	identity->abi_version = 1;
	identity->owner_extension_oid = InvalidOid;
	identity->kind = kind;
	identity->name = pstrdup(name);
	return identity;
}

static List *
mapping_attnums(HeapTuple tuple, AttrNumber catalog_attnum)
{
	bool		isnull;
	Datum		encoded;
	ArrayType  *array;
	Datum	   *values;
	bool	   *nulls;
	int			count;
	List *result = NIL;

	encoded = SysCacheGetAttr(PROPGRAPHELOID, tuple, catalog_attnum, &isnull);
	if (isnull)
		return NIL;
	array = DatumGetArrayTypeP(encoded);
	deconstruct_array(array, INT2OID, sizeof(int16), true, TYPALIGN_SHORT,
					  &values, &nulls, &count);
	for (int i = 0; i < count; i++)
	{
		if (nulls[i] || DatumGetInt16(values[i]) <= 0)
			return NIL;
		result = lappend_int(result, DatumGetInt16(values[i]));
	}
	return result;
}

static Bitmapset *
program_expression_variables(Node *expression, List *variables, bool *valid)
{
	Bitmapset  *required = NULL;
	List	   *vars;

	/* Outer references belong to native PARAM_EXEC, not local graph bindings. */
	vars = pull_vars_of_level(expression, 0);
	foreach_node(Var, var, vars)
	{
		GgcVariable *mapped = NULL;

		foreach_node(GgcVariable, variable, variables)
			if (variable->fallback_rti == var->varno)
			{
				mapped = variable;
				break;
			}
		if (!mapped)
		{
			*valid = false;
			return NULL;
		}
		required = bms_add_member(required, mapped->variable_id);
	}
	return required;
}

/*
 * A fixed expansion can only start from one connected component.  Ignore
 * direction here: another path may connect two previously separate pieces,
 * and physical traversal order is chosen later by the planner.  A predicate
 * comparing properties of two components does not join their bindings.
 */
static bool
pgq_pattern_connected(List *hops, const Bitmapset *vertices)
{
	Bitmapset  *seen = bms_make_singleton(linitial_node(GgcFixedHop, hops)->input_variable);
	bool		changed;
	bool		connected;

	do
	{
		changed = false;
		foreach_node(GgcFixedHop, hop, hops)
		{
			bool		input = bms_is_member(hop->input_variable, seen);
			bool		output = bms_is_member(hop->output_variable, seen);

			if (input != output)
			{
				seen = bms_add_member(seen, input ? hop->output_variable : hop->input_variable);
				changed = true;
			}
		}
	} while (changed);
	connected = bms_equal(seen, vertices);
	bms_free(seen);
	return connected;
}

static GgcFixedProgram *
build_pgq_fixed_program(RangeTblEntry *rte, List *graph_path,
						Query *path_query)
{
	GgcFixedProgram *program = makeNode(GgcFixedProgram);
	GgcPathConstraint *constraint = makeNode(GgcPathConstraint);
	bool		multipath = list_length(rte->graph_pattern->path_pattern_list) > 1;
	bool		valid = true;
	int			stage_id = 1;
	uint64		fingerprint = UINT64CONST(1469598103934665603);

	if (graph_path == NIL || list_length(graph_path) != list_length(path_query->rtable))
		return NULL;
	program->native_access =
		contain_vars_of_level((Node *) path_query->jointree, 1) ||
		contain_vars_of_level((Node *) path_query->targetList, 1);

	program->semantic_version = GGC_GRAPH_SEMANTIC_VERSION;
	program->frontend_kind = 1;
	program->frontend_provider = make_pgq_provider_identity(1, "pgq_frontend");
	program->catalog_provider = make_pgq_provider_identity(2, "pgq_catalog");
	program->result_provider = make_pgq_provider_identity(3, "pgq_result");
	program->graph_oid = rte->relid;
	program->graph_rti = 0;
	program->catalog_generation = 0;

	foreach_ptr(struct path_element, pe, graph_path)
	{
		struct path_factor *pf = pe->path_factor;
		HeapTuple	tuple;
		Form_pg_propgraph_element form;
		RangeTblEntry *fallback_rte;
		Relation	relation;
		Form_pg_attribute key_attribute;
		AttrNumber	identity_attnum;
		List *identity_attnums;
		Oid			opclass;
		GgcVariable *variable;

		tuple = SearchSysCache1(PROPGRAPHELOID, ObjectIdGetDatum(pe->elemoid));
		if (!HeapTupleIsValid(tuple))
			return NULL;
		form = (Form_pg_propgraph_element) GETSTRUCT(tuple);
		identity_attnums = mapping_attnums(tuple,
											 Anum_pg_propgraph_element_pgekey);
		identity_attnum = list_length(identity_attnums) == 1 ?
			linitial_int(identity_attnums) : InvalidAttrNumber;
		fallback_rte = rt_fetch(pf->factorpos + 1, path_query->rtable);
		if (identity_attnums == NIL || fallback_rte->rtekind != RTE_RELATION ||
			fallback_rte->relid != pe->reloid || form->pgerelid != pe->reloid)
		{
			ReleaseSysCache(tuple);
			return NULL;
		}
		relation = table_open(pe->reloid, AccessShareLock);
		if (linitial_int(identity_attnums) > RelationGetDescr(relation)->natts)
		{
			table_close(relation, AccessShareLock);
			ReleaseSysCache(tuple);
			return NULL;
		}
		key_attribute = TupleDescAttr(RelationGetDescr(relation),
										 linitial_int(identity_attnums) - 1);
		opclass = GetDefaultOpClass(key_attribute->atttypid, BTREE_AM_OID);
		if (key_attribute->attisdropped)
		{
			table_close(relation, AccessShareLock);
			ReleaseSysCache(tuple);
			return NULL;
		}

		variable = makeNode(GgcVariable);
		variable->variable_id = pf->factorpos + 1;
		variable->entity_kind = form->pgekind == PGEKIND_VERTEX ?
			GGC_VERTEX : GGC_EDGE;
		variable->relation_oid = pe->reloid;
		variable->element_oid = pe->elemoid;
		variable->fallback_rti = pf->factorpos + 1;
		variable->identity_attnum = identity_attnum;
		variable->identity_attnums = identity_attnums;
		variable->key_type = key_attribute->atttypid;
		variable->key_opfamily = OidIsValid(opclass) ? get_opclass_family(opclass) : InvalidOid;
		variable->key_collation = key_attribute->attcollation;
		if (identity_attnum <= 0 || !key_attribute->attnotnull ||
			!OidIsValid(opclass) ||
			(key_attribute->atttypid != INT2OID && key_attribute->atttypid != INT4OID &&
			 key_attribute->atttypid != INT8OID) ||
			relation->rd_rel->relkind != RELKIND_RELATION ||
			relation->rd_rel->relhassubclass || relation->rd_rel->relrowsecurity)
			program->native_access = true;
		/* Aliases can give one heap different graph roles/mappings. Preserve
		 * existing unaliased profiles, but do not borrow them for aliases. */
		if (strcmp(NameStr(form->pgealias), RelationGetRelationName(relation)) != 0 ||
			variable->key_type != INT8OID)
		{
			fingerprint ^= ((uint64) variable->element_oid << 32) | variable->key_type;
			fingerprint *= UINT64CONST(1099511628211);
		}
		if (form->pgekind == PGEKIND_EDGE)
		{
			variable->source_attnums = mapping_attnums(tuple,
											 Anum_pg_propgraph_element_pgesrckey);
			variable->destination_attnums = mapping_attnums(tuple,
											 Anum_pg_propgraph_element_pgedestkey);
			if (variable->source_attnums == NIL || variable->destination_attnums == NIL)
			{
				table_close(relation, AccessShareLock);
				ReleaseSysCache(tuple);
				return NULL;
			}
			variable->source_attnum = list_length(variable->source_attnums) == 1 ?
				linitial_int(variable->source_attnums) : InvalidAttrNumber;
			variable->destination_attnum = list_length(variable->destination_attnums) == 1 ?
				linitial_int(variable->destination_attnums) : InvalidAttrNumber;
			if (variable->source_attnum <= 0 || variable->destination_attnum <= 0 ||
				!TupleDescAttr(RelationGetDescr(relation), linitial_int(variable->source_attnums)-1)->attnotnull ||
				!TupleDescAttr(RelationGetDescr(relation), linitial_int(variable->destination_attnums)-1)->attnotnull)
				program->native_access = true;
		}
		table_close(relation, AccessShareLock);
		ReleaseSysCache(tuple);
		program->variables = lappend(program->variables, variable);
		fingerprint ^= (uint64) variable->relation_oid << 32 |
			(uint32) variable->fallback_rti;
		fingerprint *= UINT64CONST(1099511628211);
		/* Preserve the established canonical-layout statistics namespace.
		 * Other key/endpoint mappings must not borrow its path profiles. */
		if (variable->identity_attnum != 1 ||
			(variable->entity_kind == GGC_EDGE &&
			 (variable->source_attnum != 2 || variable->destination_attnum != 3)))
		{
			fingerprint ^= ((uint64) variable->identity_attnum << 32) |
				((uint32) variable->source_attnum << 16) | variable->destination_attnum;
			fingerprint *= UINT64CONST(1099511628211);
		}
	}

	constraint->constraint_id = 1;
	constraint->mode = GGC_WALK;
	constraint->scope_kind = multipath ? GGC_SCOPE_PATTERN : GGC_SCOPE_PATH;
	constraint->first_vertex = -1;
	constraint->last_vertex = -1;
	foreach_node(GgcVariable, variable, program->variables)
	{
		if (variable->entity_kind == GGC_EDGE)
			constraint->edge_variables = bms_add_member(
				constraint->edge_variables, variable->variable_id);
		else
		{
			constraint->vertex_variables = bms_add_member(
				constraint->vertex_variables, variable->variable_id);
			if (constraint->first_vertex < 0)
				constraint->first_vertex = variable->variable_id;
			constraint->last_vertex = variable->variable_id;
		}
	}
	program->path_constraints = list_make1(constraint);

	foreach_ptr(struct path_element, pe, graph_path)
	{
		struct path_factor *pf = pe->path_factor;
		GgcFixedHop *hop;

		if (!IS_EDGE_PATTERN(pf->kind))
			continue;
		hop = makeNode(GgcFixedHop);
		hop->stage_id = stage_id++;
		hop->edge_variable = pf->factorpos + 1;
		if (pf->kind == EDGE_PATTERN_RIGHT || pf->kind == EDGE_PATTERN_ANY)
		{
			hop->input_variable = pf->src_pf->factorpos + 1;
			hop->output_variable = pf->dest_pf->factorpos + 1;
			hop->direction = pf->kind == EDGE_PATTERN_ANY ? GGC_UNDIRECTED : GGC_OUT;
			/* Match native lowering: between different vertex elements an
			 * undirected pattern has only the catalog-compatible orientation.
			 * Equal numeric keys in different vertex tables are not aliases. */
			if (pf->kind == EDGE_PATTERN_ANY && pe->srcvertexid != pe->destvertexid)
			{
				struct path_element *input = list_nth(graph_path, pf->src_pf->factorpos);

				hop->direction = input->elemoid == pe->srcvertexid ? GGC_OUT : GGC_IN;
			}
		}
		else
		{
			hop->input_variable = pf->dest_pf->factorpos + 1;
			hop->output_variable = pf->src_pf->factorpos + 1;
			hop->direction = GGC_IN;
		}
		hop->required_variables = bms_make_singleton(hop->input_variable);
		hop->constraint_ids = list_make1_int(constraint->constraint_id);
		program->hops = lappend(program->hops, hop);
		program->stage_order = lappend_int(program->stage_order, hop->stage_id);
	}

	if (program->hops == NIL ||
		(multipath && !pgq_pattern_connected(program->hops, constraint->vertex_variables)))
		return NULL;

	foreach_node(TargetEntry, target, path_query->targetList)
	{
		GgcOutput  *output;
		Bitmapset  *required;

		if (target->resjunk)
			continue;
		required = program_expression_variables((Node *) target->expr,
												program->variables, &valid);
		if (!valid)
			return NULL;
		output = makeNode(GgcOutput);
		output->result_attnum = target->resno;
		output->fallback_expression = copyObject(target->expr);
		output->result_type = exprType((Node *) target->expr);
		output->result_typmod = exprTypmod((Node *) target->expr);
		output->result_collation = exprCollation((Node *) target->expr);
		output->required_variables = required;
		program->outputs = lappend(program->outputs, output);
		foreach_node(GgcVariable, variable, program->variables)
			if (bms_is_member(variable->variable_id, required))
				variable->user_visible = true;
	}

	if (program->outputs == NIL)
		return NULL;
	constraint->first_vertex = linitial_node(GgcFixedHop, program->hops)->input_variable;
	constraint->last_vertex = llast_node(GgcFixedHop, program->hops)->output_variable;
	/*
	 * A tree can have as many variables as a chain over the same relations.
	 * Include each edge's actual endpoints in the fingerprint of a pattern,
	 * even without a cycle.  Keep single-path statistics compatible.
	 */
	if (multipath || list_length(program->variables) != 2 * list_length(program->hops) + 1)
		foreach_node(GgcFixedHop, hop, program->hops)
		{
			if (multipath)
			{
				fingerprint ^= (uint64) hop->edge_variable;
				fingerprint *= UINT64CONST(1099511628211);
			}
			fingerprint ^= ((uint64) hop->input_variable << 32) | (uint32) hop->output_variable;
			fingerprint *= UINT64CONST(1099511628211);
		}
	/* Preserve existing all-OUT fingerprints, but never reuse their path
	 * statistics for an IN/mixed/undirected program with the same tables. */
	foreach_node(GgcFixedHop, hop, program->hops)
		if (hop->direction != GGC_OUT)
		{
			foreach_node(GgcFixedHop, directional, program->hops)
			{
				fingerprint ^= directional->direction;
				fingerprint *= UINT64CONST(1099511628211);
			}
			break;
		}
	program->semantic_fingerprint = fingerprint;
	return program;
}

/*
 * Construct a query which would not return any rows.
 *
 * More details in the prologue of generate_queries_for_graph_pattern().
 */
static Query *
generate_query_for_empty_path_pattern(RangeTblEntry *rte)
{
	Query	   *query = makeNode(Query);

	query->commandType = CMD_SELECT;
	query->graph_program_disabled = true;
	query->rtable = NIL;
	query->rteperminfos = NIL;
	query->jointree = makeFromExpr(NIL, (Node *) makeBoolConst(false, false));

	/*
	 * Even though no rows are returned, the result still projects the same
	 * columns as projected by GRAPH_TABLE clause. Do this by constructing a
	 * target list full of NULL values.
	 */
	foreach_node(TargetEntry, te, rte->graph_table_columns)
	{
		Node	   *nte = (Node *) te->expr;

		te->expr = (Expr *) makeNullConst(exprType(nte), exprTypmod(nte), exprCollation(nte));
		query->targetList = lappend(query->targetList, te);
	}

	return query;
}

/*
 * Construct a query which is UNION of given path queries.
 *
 * The UNION query derives collations of its targetlist entries from the
 * corresponding targetlist entries of the path queries. The targetlists of path
 * queries being UNION'ed already have collations assigned.  No separate
 * collation assignment required in this function.
 *
 * The function destroys given pathqueries list while constructing
 * SetOperationStmt recursively. Hence the function always returns with
 * `pathqueries` set to NIL.
 */
static Query *
generate_union_from_pathqueries(List **pathqueries)
{
	List	   *rtable = NIL;
	Query	   *sampleQuery = linitial_node(Query, *pathqueries);
	SetOperationStmt *sostmt;
	Query	   *union_query;
	int			resno;
	ListCell   *lctl,
			   *lct,
			   *lcm,
			   *lcc;

	Assert(list_length(*pathqueries) > 0);

	/* If there's only one pathquery, no need to construct a UNION query. */
	if (list_length(*pathqueries) == 1)
	{
		*pathqueries = NIL;
		return sampleQuery;
	}

	sostmt = castNode(SetOperationStmt,
					  generate_setop_from_pathqueries(*pathqueries, &rtable, NULL));

	/* Encapsulate the set operation statement into a Query. */
	union_query = makeNode(Query);
	union_query->commandType = CMD_SELECT;
	/* Each leaf retains its own program. UNION ALL is not itself a region. */
	union_query->rtable = rtable;
	union_query->setOperations = (Node *) sostmt;
	union_query->rteperminfos = NIL;
	union_query->jointree = makeFromExpr(NIL, NULL);

	/*
	 * Generate dummy targetlist for outer query using column names from one
	 * of the queries and common datatypes/collations of topmost set
	 * operation.  It shouldn't matter which query. Also it shouldn't matter
	 * which RT index is used as varno in the target list entries, as long as
	 * it corresponds to a real RT entry; else funny things may happen when
	 * the tree is mashed by rule rewriting. So we use 1 since there's always
	 * one RT entry at least.
	 */
	Assert(rt_fetch(1, rtable));
	union_query->targetList = NULL;
	resno = 1;
	forfour(lct, sostmt->colTypes,
			lcm, sostmt->colTypmods,
			lcc, sostmt->colCollations,
			lctl, sampleQuery->targetList)
	{
		Oid			colType = lfirst_oid(lct);
		int32		colTypmod = lfirst_int(lcm);
		Oid			colCollation = lfirst_oid(lcc);
		TargetEntry *sample_tle = (TargetEntry *) lfirst(lctl);
		char	   *colName;
		TargetEntry *tle;
		Var		   *var;

		Assert(!sample_tle->resjunk);
		colName = pstrdup(sample_tle->resname);
		var = makeVar(1, sample_tle->resno, colType, colTypmod, colCollation, 0);
		var->location = exprLocation((Node *) sample_tle->expr);
		tle = makeTargetEntry((Expr *) var, (AttrNumber) resno++, colName, false);
		union_query->targetList = lappend(union_query->targetList, tle);
	}

	*pathqueries = NIL;
	return union_query;
}

/*
 * Construct a query which is UNION of all the given path queries.
 *
 * The function destroys given pathqueries list while constructing
 * SetOperationStmt recursively.
 */
static Node *
generate_setop_from_pathqueries(List *pathqueries, List **rtable, List **targetlist)
{
	SetOperationStmt *sostmt;
	Query	   *lquery;
	Node	   *rarg;
	RangeTblRef *lrtr = makeNode(RangeTblRef);
	List	   *rtargetlist;
	ParseNamespaceItem *pni;

	/* Guard against stack overflow due to many path queries. */
	check_stack_depth();

	/* Recursion termination condition. */
	if (list_length(pathqueries) == 0)
	{
		*targetlist = NIL;
		return NULL;
	}

	lquery = linitial_node(Query, pathqueries);

	/*
	 * Each path query will become a subquery of the UNION statement. So any
	 * Vars that already refer outside the path query must be adjusted for
	 * additional query level.
	 */
	IncrementVarSublevelsUp((Node *) lquery, 1, 1);

	pni = addRangeTableEntryForSubquery(make_parsestate(NULL), lquery, NULL,
										false, false);
	*rtable = lappend(*rtable, pni->p_rte);
	lrtr->rtindex = list_length(*rtable);
	rarg = generate_setop_from_pathqueries(list_delete_first(pathqueries), rtable, &rtargetlist);
	if (rarg == NULL)
	{
		/*
		 * No further path queries in the list. Convert the last query into a
		 * RangeTblRef as expected by SetOperationStmt. Extract a list of the
		 * non-junk TLEs for upper-level processing.
		 */
		if (targetlist)
		{
			*targetlist = NIL;
			foreach_node(TargetEntry, tle, lquery->targetList)
			{
				if (!tle->resjunk)
					*targetlist = lappend(*targetlist, tle);
			}
		}
		return (Node *) lrtr;
	}

	sostmt = makeNode(SetOperationStmt);
	sostmt->op = SETOP_UNION;
	sostmt->all = true;
	sostmt->larg = (Node *) lrtr;
	sostmt->rarg = rarg;
	constructSetOpTargetlist(NULL, sostmt, lquery->targetList, rtargetlist, targetlist, "UNION", false);

	return (Node *) sostmt;
}

/*
 * Construct a path_element object for the graph element given by `elemoid`
 * satisfied by the path factor `pf`.
 *
 * If the type of graph element does not fit the element pattern kind, the
 * function returns NULL.
 */
static struct path_element *
create_pe_for_element(struct path_factor *pf, Oid elemoid)
{
	HeapTuple	eletup = SearchSysCache1(PROPGRAPHELOID, ObjectIdGetDatum(elemoid));
	Form_pg_propgraph_element pgeform;
	struct path_element *pe;

	if (!eletup)
		elog(ERROR, "cache lookup failed for property graph element %u", elemoid);
	pgeform = ((Form_pg_propgraph_element) GETSTRUCT(eletup));

	if ((pgeform->pgekind == PGEKIND_VERTEX && pf->kind != VERTEX_PATTERN) ||
		(pgeform->pgekind == PGEKIND_EDGE && !IS_EDGE_PATTERN(pf->kind)))
	{
		ReleaseSysCache(eletup);
		return NULL;
	}

	pe = palloc0_object(struct path_element);
	pe->path_factor = pf;
	pe->elemoid = elemoid;
	pe->reloid = pgeform->pgerelid;

	/*
	 * When a path is converted into a query
	 * (generate_query_for_graph_path()), a RangeTblEntry will be created for
	 * every element in the path.  Fixing rtindexes of RangeTblEntrys here
	 * makes it possible to craft elements' qual expressions only once while
	 * we have access to the catalog entry. Otherwise they need to be crafted
	 * as many times as the number of paths a given element appears in,
	 * fetching catalog entry again each time.  Hence we simply assume
	 * RangeTblEntrys will be created in the same order in which the
	 * corresponding path factors appear in the list of path factors
	 * representing a path pattern. That way their rtindexes will be same as
	 * path_factor::factorpos + 1.
	 */
	if (IS_EDGE_PATTERN(pf->kind))
	{
		pe->srcvertexid = pgeform->pgesrcvertexid;
		pe->destvertexid = pgeform->pgedestvertexid;
		Assert(pf->src_pf && pf->dest_pf);

		pe->src_quals = build_edge_vertex_link_quals(eletup, pf->factorpos + 1, pf->src_pf->factorpos + 1,
													 pe->srcvertexid,
													 Anum_pg_propgraph_element_pgesrckey,
													 Anum_pg_propgraph_element_pgesrcref,
													 Anum_pg_propgraph_element_pgesrceqop);
		pe->dest_quals = build_edge_vertex_link_quals(eletup, pf->factorpos + 1, pf->dest_pf->factorpos + 1,
													  pe->destvertexid,
													  Anum_pg_propgraph_element_pgedestkey,
													  Anum_pg_propgraph_element_pgedestref,
													  Anum_pg_propgraph_element_pgedesteqop);
	}

	ReleaseSysCache(eletup);

	return pe;
}

/*
 * Returns the list of OIDs of graph labels which the given label expression
 * resolves to in the given property graph.
 */
static List *
get_labels_for_expr(Oid propgraphid, Node *labelexpr)
{
	List	   *label_oids;

	if (!labelexpr)
	{
		Relation	rel;
		SysScanDesc scan;
		ScanKeyData key[1];
		HeapTuple	tup;

		/*
		 * According to section 9.2 "Contextual inference of a set of labels"
		 * subclause 2.a.ii of SQL/PGQ standard, element pattern which does
		 * not have a label expression is considered to have label expression
		 * equivalent to '%|!%' which is set of all labels.
		 */
		label_oids = NIL;
		rel = table_open(PropgraphLabelRelationId, AccessShareLock);
		ScanKeyInit(&key[0],
					Anum_pg_propgraph_label_pglpgid,
					BTEqualStrategyNumber,
					F_OIDEQ, ObjectIdGetDatum(propgraphid));
		scan = systable_beginscan(rel, PropgraphLabelGraphNameIndexId,
								  true, NULL, 1, key);
		while (HeapTupleIsValid(tup = systable_getnext(scan)))
		{
			Form_pg_propgraph_label label = (Form_pg_propgraph_label) GETSTRUCT(tup);

			label_oids = lappend_oid(label_oids, label->oid);
		}
		systable_endscan(scan);
		table_close(rel, AccessShareLock);
	}
	else if (IsA(labelexpr, GraphLabelRef))
	{
		GraphLabelRef *glr = castNode(GraphLabelRef, labelexpr);

		label_oids = list_make1_oid(glr->labelid);
	}
	else if (IsA(labelexpr, BoolExpr))
	{
		BoolExpr   *be = castNode(BoolExpr, labelexpr);
		List	   *label_exprs = be->args;

		label_oids = NIL;
		foreach_node(GraphLabelRef, glr, label_exprs)
			label_oids = lappend_oid(label_oids, glr->labelid);
	}
	else
	{
		/*
		 * should not reach here since gram.y will not generate a label
		 * expression with other node types.
		 */
		elog(ERROR, "unsupported label expression node: %d", (int) nodeTag(labelexpr));
	}

	return label_oids;
}

/*
 * Return a list of all the graph elements that satisfy the graph element pattern
 * represented by the given path_factor `pf`.
 *
 * First we find all the graph labels that satisfy the label expression in path
 * factor. Each label is associated with one or more graph elements.  A union of
 * all such elements satisfies the element pattern. We create one path_element
 * object representing every element whose graph element kind qualifies the
 * element pattern kind. A list of all such path_element objects is returned.
 *
 * Note that we need to report an error for an explicitly specified label which
 * is not associated with any graph element of the required kind. So we have to
 * treat each label separately. Without that requirement we could have collected
 * all the unique elements first and then created path_element objects for them
 * to simplify the code.
 */
static List *
get_path_elements_for_path_factor(Oid propgraphid, struct path_factor *pf)
{
	List	   *label_oids = get_labels_for_expr(propgraphid, pf->labelexpr);
	List	   *elem_oids_seen = NIL;
	List	   *pf_elem_oids = NIL;
	List	   *path_elements = NIL;
	List	   *unresolved_labels = NIL;
	Relation	rel;
	SysScanDesc scan;
	ScanKeyData key[1];
	HeapTuple	tup;

	/*
	 * A property graph element can be either a vertex or an edge. Other types
	 * of path factors like nested path pattern need to be handled separately
	 * when supported.
	 */
	Assert(pf->kind == VERTEX_PATTERN || IS_EDGE_PATTERN(pf->kind));

	rel = table_open(PropgraphElementLabelRelationId, AccessShareLock);
	foreach_oid(labeloid, label_oids)
	{
		bool		found = false;

		ScanKeyInit(&key[0],
					Anum_pg_propgraph_element_label_pgellabelid,
					BTEqualStrategyNumber,
					F_OIDEQ, ObjectIdGetDatum(labeloid));
		scan = systable_beginscan(rel, PropgraphElementLabelLabelIndexId, true,
								  NULL, 1, key);
		while (HeapTupleIsValid(tup = systable_getnext(scan)))
		{
			Form_pg_propgraph_element_label label_elem = (Form_pg_propgraph_element_label) GETSTRUCT(tup);
			Oid			elem_oid = label_elem->pgelelid;

			if (!list_member_oid(elem_oids_seen, elem_oid))
			{
				/*
				 * Create path_element object if the new element qualifies the
				 * element pattern kind.
				 */
				struct path_element *pe = create_pe_for_element(pf, elem_oid);

				if (pe)
				{
					path_elements = lappend(path_elements, pe);

					/* Remember qualified elements. */
					pf_elem_oids = lappend_oid(pf_elem_oids, elem_oid);
					found = true;
				}

				/*
				 * Remember qualified and unqualified elements processed so
				 * far to avoid processing already processed elements again.
				 */
				elem_oids_seen = lappend_oid(elem_oids_seen, label_elem->pgelelid);
			}
			else if (list_member_oid(pf_elem_oids, elem_oid))
			{
				/*
				 * The graph element is known to qualify the given element
				 * pattern. Flag that the current label has at least one
				 * qualified element associated with it.
				 */
				found = true;
			}
		}

		if (!found)
		{
			/*
			 * We did not find any qualified element associated with this
			 * label. The label or its properties can not be associated with
			 * the given element pattern. Throw an error if the label was
			 * explicitly specified in the element pattern. Otherwise remember
			 * it for later use.
			 */
			if (!pf->labelexpr)
				unresolved_labels = lappend_oid(unresolved_labels, labeloid);
			else
				ereport(ERROR,
						(errcode(ERRCODE_UNDEFINED_OBJECT),
						 errmsg("no property graph element of type \"%s\" has label \"%s\" associated with it in property graph \"%s\"",
								pf->kind == VERTEX_PATTERN ? "vertex" : "edge",
								get_propgraph_label_name(labeloid),
								get_rel_name(propgraphid))));
		}

		systable_endscan(scan);
	}
	table_close(rel, AccessShareLock);

	/*
	 * Remove the labels which were not explicitly mentioned in the label
	 * expression but do not have any qualified elements associated with them.
	 * Properties associated with such labels may not be referenced. See
	 * replace_property_refs_mutator() for more details.
	 */
	pf->labeloids = list_difference_oid(label_oids, unresolved_labels);

	return path_elements;
}

/*
 * Mutating property references into table variables
 */

struct replace_property_refs_context
{
	Oid			propgraphid;
	const List *mappings;
};

static Node *
replace_property_refs_mutator(Node *node, struct replace_property_refs_context *context)
{
	if (node == NULL)
		return NULL;
	if (IsA(node, Var))
	{
		Var		   *var = (Var *) node;
		Var		   *newvar = copyObject(var);

		/*
		 * If it's already a Var, then it was a lateral reference.  Since we
		 * are in a subquery after the rewrite, we have to increase the level
		 * by one.
		 */
		newvar->varlevelsup++;

		return (Node *) newvar;
	}
	else if (IsA(node, GraphPropertyRef))
	{
		GraphPropertyRef *gpr = (GraphPropertyRef *) node;
		Node	   *n = NULL;
		struct path_element *found_mapping = NULL;
		struct path_factor *mapping_factor = NULL;
		List	   *unrelated_labels = NIL;

		foreach_ptr(struct path_element, m, context->mappings)
		{
			if (m->path_factor->variable && strcmp(gpr->elvarname, m->path_factor->variable) == 0)
			{
				found_mapping = m;
				break;
			}
		}

		/*
		 * transformGraphTablePropertyRef() would not create a
		 * GraphPropertyRef for a variable which is not present in the graph
		 * path pattern.
		 */
		Assert(found_mapping);

		mapping_factor = found_mapping->path_factor;

		/*
		 * Find property definition for given element through any of the
		 * associated labels qualifying the given element pattern.
		 */
		foreach_oid(labeloid, mapping_factor->labeloids)
		{
			Oid			elem_labelid = GetSysCacheOid2(PROPGRAPHELEMENTLABELELEMENTLABEL,
													   Anum_pg_propgraph_element_label_oid,
													   ObjectIdGetDatum(found_mapping->elemoid),
													   ObjectIdGetDatum(labeloid));

			if (OidIsValid(elem_labelid))
			{
				HeapTuple	tup = SearchSysCache2(PROPGRAPHLABELPROP, ObjectIdGetDatum(elem_labelid),
												  ObjectIdGetDatum(gpr->propid));

				if (!tup)
				{
					/*
					 * The label is associated with the given element but it
					 * is not associated with the required property. Check
					 * next label.
					 */
					continue;
				}

				n = stringToNode(TextDatumGetCString(SysCacheGetAttrNotNull(PROPGRAPHLABELPROP,
																			tup, Anum_pg_propgraph_label_property_plpexpr)));
				ChangeVarNodes(n, 1, mapping_factor->factorpos + 1, 0);

				ReleaseSysCache(tup);
			}
			else
			{
				/*
				 * Label is not associated with the element but it may be
				 * associated with the property through some other element.
				 * Save it for later use.
				 */
				unrelated_labels = lappend_oid(unrelated_labels, labeloid);
			}
		}

		/* See if we can resolve the property in some other way. */
		if (!n)
		{
			bool		prop_associated = false;

			foreach_oid(loid, unrelated_labels)
			{
				if (is_property_associated_with_label(loid, gpr->propid))
				{
					prop_associated = true;
					break;
				}
			}

			if (prop_associated)
			{
				/*
				 * The property is associated with at least one of the labels
				 * that satisfy given element pattern. If it's associated with
				 * the given element (through some other label), use
				 * corresponding value expression. Otherwise NULL. Ref.
				 * SQL/PGQ standard section 6.5 Property Reference, General
				 * Rule 2.b.
				 */
				n = get_element_property_expr(found_mapping->elemoid, gpr->propid,
											  mapping_factor->factorpos + 1);

				if (!n)
					n = (Node *) makeNullConst(gpr->typeId, gpr->typmod, gpr->collation);
			}

		}

		if (!n)
			ereport(ERROR,
					errcode(ERRCODE_UNDEFINED_OBJECT),
					errmsg("property \"%s\" for element variable \"%s\" not found",
						   get_propgraph_property_name(gpr->propid), mapping_factor->variable));

		return n;
	}

	return expression_tree_mutator(node, replace_property_refs_mutator, context);
}

static Node *
replace_property_refs(Oid propgraphid, Node *node, const List *mappings)
{
	struct replace_property_refs_context context;

	context.mappings = mappings;
	context.propgraphid = propgraphid;

	return replace_property_refs_mutator(node, &context);
}

/*
 * Build join qualification expressions between edge and vertex tables.
 */
static List *
build_edge_vertex_link_quals(HeapTuple edgetup, int edgerti, int refrti, Oid refid, AttrNumber catalog_key_attnum, AttrNumber catalog_ref_attnum, AttrNumber catalog_eqop_attnum)
{
	List	   *quals = NIL;
	Form_pg_propgraph_element pgeform;
	Datum		datum;
	Datum	   *d1,
			   *d2,
			   *d3;
	int			n1,
				n2,
				n3;
	ParseState *pstate = make_parsestate(NULL);
	Oid			refrelid = GetSysCacheOid1(PROPGRAPHELOID, Anum_pg_propgraph_element_pgerelid, ObjectIdGetDatum(refid));

	pgeform = (Form_pg_propgraph_element) GETSTRUCT(edgetup);

	datum = SysCacheGetAttrNotNull(PROPGRAPHELOID, edgetup, catalog_key_attnum);
	deconstruct_array_builtin(DatumGetArrayTypeP(datum), INT2OID, &d1, NULL, &n1);

	datum = SysCacheGetAttrNotNull(PROPGRAPHELOID, edgetup, catalog_ref_attnum);
	deconstruct_array_builtin(DatumGetArrayTypeP(datum), INT2OID, &d2, NULL, &n2);

	datum = SysCacheGetAttrNotNull(PROPGRAPHELOID, edgetup, catalog_eqop_attnum);
	deconstruct_array_builtin(DatumGetArrayTypeP(datum), OIDOID, &d3, NULL, &n3);

	if (n1 != n2)
		elog(ERROR, "array size key (%d) vs ref (%d) mismatch for element ID %u", catalog_key_attnum, catalog_ref_attnum, pgeform->oid);
	if (n1 != n3)
		elog(ERROR, "array size key (%d) vs operator (%d) mismatch for element ID %u", catalog_key_attnum, catalog_eqop_attnum, pgeform->oid);

	for (int i = 0; i < n1; i++)
	{
		AttrNumber	keyattn = DatumGetInt16(d1[i]);
		AttrNumber	refattn = DatumGetInt16(d2[i]);
		Oid			eqop = DatumGetObjectId(d3[i]);
		Var		   *keyvar;
		Var		   *refvar;
		Oid			atttypid;
		int32		atttypmod;
		Oid			attcoll;
		HeapTuple	tup;
		Form_pg_operator opform;
		List	   *args;
		Oid			actual_arg_types[2];
		Oid			declared_arg_types[2];
		OpExpr	   *linkqual;

		get_atttypetypmodcoll(pgeform->pgerelid, keyattn, &atttypid, &atttypmod, &attcoll);
		keyvar = makeVar(edgerti, keyattn, atttypid, atttypmod, attcoll, 0);
		get_atttypetypmodcoll(refrelid, refattn, &atttypid, &atttypmod, &attcoll);
		refvar = makeVar(refrti, refattn, atttypid, atttypmod, attcoll, 0);

		tup = SearchSysCache1(OPEROID, ObjectIdGetDatum(eqop));
		if (!HeapTupleIsValid(tup))
			elog(ERROR, "cache lookup failed for operator %u", eqop);
		opform = (Form_pg_operator) GETSTRUCT(tup);
		/* An equality operator is a binary operator returning boolean result. */
		Assert(opform->oprkind == 'b'
			   && RegProcedureIsValid(opform->oprcode)
			   && opform->oprresult == BOOLOID
			   && !get_func_retset(opform->oprcode));

		/*
		 * Prepare operands and cast them to the types required by the
		 * equality operator. Similar to PK/FK quals, referenced vertex key is
		 * used as left operand and referencing edge key is used as right
		 * operand.
		 */
		args = list_make2(refvar, keyvar);
		actual_arg_types[0] = exprType((Node *) refvar);
		actual_arg_types[1] = exprType((Node *) keyvar);
		declared_arg_types[0] = opform->oprleft;
		declared_arg_types[1] = opform->oprright;
		make_fn_arguments(pstate, args, actual_arg_types, declared_arg_types);

		linkqual = makeNode(OpExpr);
		linkqual->opno = opform->oid;
		linkqual->opfuncid = opform->oprcode;
		linkqual->opresulttype = opform->oprresult;
		linkqual->opretset = false;
		/* opcollid and inputcollid will be set by parse_collate.c */
		linkqual->args = args;
		linkqual->location = -1;

		ReleaseSysCache(tup);
		quals = lappend(quals, linkqual);
	}

	assign_expr_collations(pstate, (Node *) quals);

	return quals;
}

/*
 * Check if the given property is associated with the given label.
 *
 * A label projects the same set of properties through every element it is
 * associated with. Find any of the elements and return true if that element is
 * associated with the given property. False otherwise.
 */
static bool
is_property_associated_with_label(Oid labeloid, Oid propoid)
{
	Relation	rel;
	SysScanDesc scan;
	ScanKeyData key[1];
	HeapTuple	tup;
	bool		associated = false;

	rel = table_open(PropgraphElementLabelRelationId, RowShareLock);
	ScanKeyInit(&key[0],
				Anum_pg_propgraph_element_label_pgellabelid,
				BTEqualStrategyNumber,
				F_OIDEQ, ObjectIdGetDatum(labeloid));
	scan = systable_beginscan(rel, PropgraphElementLabelLabelIndexId,
							  true, NULL, 1, key);

	if (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_propgraph_element_label ele_label = (Form_pg_propgraph_element_label) GETSTRUCT(tup);

		associated = SearchSysCacheExists2(PROPGRAPHLABELPROP,
										   ObjectIdGetDatum(ele_label->oid), ObjectIdGetDatum(propoid));
	}
	systable_endscan(scan);
	table_close(rel, RowShareLock);

	return associated;
}

/*
 * If given element has the given property associated with it, through any of
 * the associated labels, return value expression of the property. Otherwise
 * NULL.
 */
static Node *
get_element_property_expr(Oid elemoid, Oid propoid, int rtindex)
{
	Relation	rel;
	SysScanDesc scan;
	ScanKeyData key[1];
	HeapTuple	labeltup;
	Node	   *n = NULL;

	rel = table_open(PropgraphElementLabelRelationId, RowShareLock);
	ScanKeyInit(&key[0],
				Anum_pg_propgraph_element_label_pgelelid,
				BTEqualStrategyNumber,
				F_OIDEQ, ObjectIdGetDatum(elemoid));
	scan = systable_beginscan(rel, PropgraphElementLabelElementLabelIndexId,
							  true, NULL, 1, key);

	while (HeapTupleIsValid(labeltup = systable_getnext(scan)))
	{
		Form_pg_propgraph_element_label ele_label = (Form_pg_propgraph_element_label) GETSTRUCT(labeltup);

		HeapTuple	proptup = SearchSysCache2(PROPGRAPHLABELPROP,
											  ObjectIdGetDatum(ele_label->oid), ObjectIdGetDatum(propoid));

		if (!proptup)
			continue;
		n = stringToNode(TextDatumGetCString(SysCacheGetAttrNotNull(PROPGRAPHLABELPROP,
																	proptup, Anum_pg_propgraph_label_property_plpexpr)));
		ChangeVarNodes(n, 1, rtindex, 0);

		ReleaseSysCache(proptup);
		break;
	}
	systable_endscan(scan);
	table_close(rel, RowShareLock);

	return n;
}
