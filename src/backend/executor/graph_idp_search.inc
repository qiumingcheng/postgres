/*
 * Bridge between the PGQ admission/costing code and graphidp.c.  A search
 * result is only an order to try.  All final candidates go back through the
 * same physical index, privilege, predicate and visibility checks.
 */
static bool
pgq_idp_has_index(RelOptInfo *rel, AttrNumber key)
{
	foreach_node(IndexOptInfo, index, rel->indexlist)
		if (!index->hypothetical && index->relam == BTREE_AM_OID &&
			index->nkeycolumns > 0 && index->indexkeys[0] == key &&
			index->opfamily[0] == INTEGER_BTREE_FAM_OID &&
			index->indpred == NIL && index->indexprs == NIL)
			return true;
	return false;
}

/* Reuse the regular fanout estimator (including direction, n_distinct
 * and MCVs for a constant anchor).  Full index costing is much
 * more expensive and is reserved for the shortlisted orders. */
static void
pgq_idp_step(PlannerInfo *root, GgcFixedProgram *program, GgcFixedHop *hop,
			 GgcIdpStep *step)
{
	GgcVariable *edge = pgq_program_variable(program, hop->edge_variable);
	GgcVariable *input = pgq_program_variable(program, hop->input_variable);
	GgcVariable *output = pgq_program_variable(program, hop->output_variable);
	RelOptInfo *rel = root->simple_rel_array[edge->fallback_rti];
	int			vertices[2] = {input->fallback_rti, output->fallback_rti};
	int			edge_rti = edge->fallback_rti;
	int			position = 0;
	GgcGraphEstimateRequest estimate = {0};
	List	   *edge_quals;

	if ((hop->direction != GGC_IN && !pgq_idp_has_index(rel, edge->source_attnum)) ||
		(hop->direction != GGC_OUT && !pgq_idp_has_index(rel, edge->destination_attnum)))
		return;
	estimate.hops = 1;
	pgq_fallback_estimates(root, &edge_rti, vertices, &position,
						   &hop->direction, &estimate);
	edge_quals = pgq_input_restrictions_remaining(root, input, edge, hop->direction);
	step->enabled = true;
	step->fanout = estimate.fallback_fanouts[0];
	if (step->fanout <= 0)
		step->fanout = Max(1, rel->tuples) /
			Max(1, root->simple_rel_array[vertices[0]]->tuples);
	step->selectivity = clauselist_selectivity(root, edge_quals, edge_rti, JOIN_INNER, NULL);
	step->vertex_selectivity = pgq_vertex_selectivity(root, output, edge,
		hop->direction, edge_quals, estimate.endpoint_ndistinct[0], &step->closure_selectivity);
	if (step->fanout <= 1.0)
		step->closure_selectivity = 1.0;
	step->lookup_cost = (hop->direction == GGC_UNDIRECTED ? 2 : 1) *
		(random_page_cost + cpu_index_tuple_cost);
	step->tuple_cost = cpu_tuple_cost + cpu_operator_cost +
		step->selectivity * (random_page_cost + cpu_index_tuple_cost);
}

/* For a small uniform star an indexed center already supplies its single
 * seed.  Each arm has the same local work.  Avoid planning every permutation
 * for a short query; leave long, mixed, or selectively filtered arms to IDP. */
static bool
pgq_uniform_star(PlannerInfo *root, GgcFixedProgram *program,
				 GgcFixedHop **hops, int count)
{
	GgcVariable *center = pgq_program_variable(program, hops[0]->input_variable);
	GgcVariable *first = pgq_program_variable(program, hops[0]->edge_variable);
	GgcVariable *leaf = pgq_program_variable(program, hops[0]->output_variable);

	if (!center || !first || !leaf ||
		!pgq_single_anchor(root, root->simple_rel_array[center->fallback_rti]))
		return false;
	for (int i = 0; i < count; i++)
	{
		GgcFixedHop *hop = hops[i];
		GgcVariable *edge = pgq_program_variable(program, hop->edge_variable);
		GgcVariable *vertex = pgq_program_variable(program, hop->output_variable);

		if (!edge || !vertex || hop->input_variable != center->variable_id ||
			hop->direction != hops[0]->direction || edge->element_oid != first->element_oid ||
			vertex->element_oid != leaf->element_oid ||
			pgq_input_restrictions_remaining(root, center, edge, hop->direction) ||
			root->simple_rel_array[vertex->fallback_rti]->baserestrictinfo)
			return false;
	}
	return true;
}

/* Nonlinear patterns need a connectivity-aware ordering.  Keep
 * the single-anchor endpoint-set shortcut and tiny linear queries cheap. */
static bool
pgq_idp_prepare(PlannerInfo *root, GgcFixedProgram *program, GgcFixedHop **hops,
				int count, bool chain, int budget, GgcIdpResult *result, bool *meet)
{
	GgcIdpRequest request = {0};
	GgcIdpVertex *vertices;
	GgcIdpEdge *edges;
	int			qualified = 0;
	bool		interior = false;
	bool		complex = !chain || list_length(program->variables) != 2 * count + 1;

	if (!enable_graph_idp || budget <= 1 || count > GGC_IDP_MAX_EDGES ||
		count < 2 || (count < 3 && !complex) || root->parse->hasRowSecurity ||
		program->native_access || list_length(program->variables) > 2 * count + 1)
		return false;
	/* Reject simple end-anchored chains before allocating a search or
	 * walking expressions. This is only a shape test. Every admitted
	 * variable still passes the full eligibility checks below. */
	foreach_node(GgcVariable, variable, program->variables)
	{
		int			rti = variable->fallback_rti;

		if (variable->entity_kind != GGC_VERTEX)
			continue;
		if (rti <= 0 || rti >= root->simple_rel_array_size ||
			!root->simple_rel_array[rti])
			return false;
		if (root->simple_rel_array[rti]->baserestrictinfo)
		{
			qualified++;
			interior |= variable->variable_id != hops[0]->input_variable &&
				variable->variable_id != hops[count - 1]->output_variable;
		}
	}
	if (!complex && !interior && qualified < 2 &&
		(qualified || count < PGQ_AUTO_LONG_CHAIN_HOPS || root->parse->distinctClause))
		return false;

	vertices = palloc0((count + 1) * sizeof(*vertices));
	foreach_node(GgcVariable, variable, program->variables)
	{
		RelOptInfo *rel;
		int			rti = variable->fallback_rti;

		if (rti <= 0 || rti >= root->simple_rel_array_size ||
			!(rel = root->simple_rel_array[rti]) || rel->reloptkind != RELOPT_BASEREL ||
			planner_rt_fetch(rti, root)->securityQuals != NIL ||
			contain_volatile_functions((Node *) rel->baserestrictinfo))
			return false;
		if (variable->entity_kind == GGC_VERTEX)
		{
			GgcIdpVertex *v;

			if (request.nvertices >= count + 1)
				return false;
			v = &vertices[request.nvertices++];
			v->id = variable->variable_id;
			v->can_start = rel->cheapest_total_path &&
				bms_is_empty(PATH_REQ_OUTER(rel->cheapest_total_path)) &&
				bms_is_empty(rel->lateral_relids);
			v->cost = v->can_start ? rel->cheapest_total_path->total_cost : 0;
			v->rows = rel->rows;
		}
	}
	if (!chain && qualified == 1 && count < PGQ_AUTO_LONG_CHAIN_HOPS &&
		request.nvertices == count + 1 && pgq_uniform_star(root, program, hops, count))
		return false;
	edges = palloc0(count * sizeof(*edges));
	for (int i = 0; i < count; i++)
	{
		GgcFixedHop *hop = hops[i];
		GgcFixedHop *back = pgq_ordered_hop(hop, true);
		GgcVariable *edge = pgq_program_variable(program, hop->edge_variable);
		GgcVariable *src = pgq_program_variable(program, hop->input_variable);
		GgcVariable *dst = pgq_program_variable(program, hop->output_variable);

		if (!edge || !src || !dst || edge->entity_kind != GGC_EDGE ||
			src->entity_kind != GGC_VERTEX || dst->entity_kind != GGC_VERTEX ||
			!pgq_key_type_supported(edge->key_type) ||
			!pgq_key_type_supported(src->key_type) || !pgq_key_type_supported(dst->key_type) ||
			!pgq_key_type_supported(get_atttype(edge->relation_oid, edge->source_attnum)) ||
			!pgq_key_type_supported(get_atttype(edge->relation_oid, edge->destination_attnum)))
			return false;
		edges[i].from = src->variable_id;
		edges[i].to = dst->variable_id;
		pgq_idp_step(root, program, hop, &edges[i].forward);
		pgq_idp_step(root, program, back, &edges[i].reverse);
	}
	request.nedges = count;
	request.vertices = vertices;
	request.edges = edges;
	request.max_states = graph_idp_max_states;
	*meet = budget >= 3 && !complex && count >= 3 && qualified == 2 && !interior;
	/* A long chain may have many more feasible starts than slots in the
	 * physical tournament. Keep both endpoint orders for a meet, even if
	 * neither *complete* traversal would be competitive on its own. */
	request.max_plans = *meet ? Max(budget - 1, request.nvertices) : budget;
	if (!GgcGraphIdpSearch(&request, result))
		return false;
	if (*meet)
	{
		int			front = 0;

		for (int i = 0; i < result->nplans && front < 2; i++)
		{
			GgcIdpPlan	plan = result->plans[i];

			if (plan.anchor != hops[0]->input_variable &&
				plan.anchor != hops[count - 1]->output_variable)
				continue;
			if (front && result->plans[0].anchor == plan.anchor)
				continue;
			memmove(result->plans + front + 1, result->plans + front,
					(i - front) * sizeof(plan));
			result->plans[front++] = plan;
		}
		if (result->nplans > budget - 1)
		{
			result->nplans = budget - 1;
			result->shortlist_limited = true;
		}
	}
	return true;
}

/* Position refers to the first appearance in the written vertex order,
 * independent of sparse variable IDs or the physical expansion sequence. */
static int
pgq_idp_anchor(GgcFixedProgram *program, int id)
{
	int			position = 0;

	foreach_node(GgcVariable, variable, program->variables)
		if (variable->entity_kind == GGC_VERTEX)
		{
			if (variable->variable_id == id)
				return position;
			position++;
		}
	elog(ERROR, "unknown IDP graph anchor");
	pg_unreachable();
}

static GgcFixedProgram *
pgq_idp_program(GgcFixedProgram *original, GgcFixedHop **hops,
				int count, const GgcIdpPlan *order)
{
	GgcFixedProgram *program = palloc(sizeof(*program));

	*program = *original;
	program->hops = NIL;
	for (int i = 0; i < count; i++)
		program->hops = lappend(program->hops,
								pgq_ordered_hop(hops[order->order[i]], order->reverse[i]));
	pgq_finish_order(program);
	return program;
}

static List *
pgq_idp_metadata(List *metadata, const GgcIdpResult *search, bool direct)
{
	metadata = lappend(metadata, makeInteger(search->attempts));
	metadata = lappend(metadata, makeInteger(search->states));
	metadata = lappend(metadata, makeInteger(search->rounds));
	return lappend(metadata, makeInteger(direct));
}
